/*
 * wireviewctl - CLI tool for the WireView Pro II daemon
 *
 * Connects to the wireviewd Unix socket to send commands,
 * or reads hwmon sysfs attributes for sensor data, or (--serial)
 * reads the device over its serial port with no daemon or module.
 *
 * Usage: wireviewctl <command> [args]
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <stdint.h>
#include <errno.h>
#include <dirent.h>
#include <fcntl.h>
#include <time.h>
#include <poll.h>
#include <signal.h>
#include <termios.h>
#include <netdb.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/time.h>
#include <sys/random.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/ioctl.h>
#include <strings.h>
#include <grp.h>
#include <linux/limits.h>

#include "sha256.h"

#ifndef SOCK_PATH
#define SOCK_PATH "/run/wireviewd.sock"
#endif

/* Package version, injected by the Makefile (-DWIREVIEW_PKG_VERSION="x.y.z"). */
#ifndef WIREVIEW_PKG_VERSION
#define WIREVIEW_PKG_VERSION "unknown"
#endif

/* Socket protocol command types (must match wireviewd) */
#define WCMD_GET_DEVICE_INFO   0x01
#define WCMD_CLEAR_FAULTS      0x02
#define WCMD_READ_CONFIG       0x03
#define WCMD_WRITE_CONFIG      0x04
#define WCMD_SCREEN_CMD        0x05
#define WCMD_NVM_CMD           0x06
#define WCMD_READ_BUILD        0x07
#define WCMD_ENTER_BOOTLOADER  0x08
#define WCMD_RELOAD_CONFIG     0x0B	/* re-read /etc/wireview/config */
#define WCMD_LIST_DEVICES      0x0C	/* every device the daemon has seen */
#define WCMD_SELECT_DEVICE     0x0D	/* address this connection to one */

/* Response status */
#define RESP_OK            0
#define RESP_ERROR         1
#define RESP_NOT_CONNECTED 2
#define RESP_DENIED        3	/* privileged command, peer not root or in "wireview" */
#define RESP_NO_DEVICE     4	/* SELECT_DEVICE: no device with that UID */

/* sock_command() return values other than 0 */
#define SOCK_FAIL     (-1)
#define SOCK_DENIED   (-2)
#define SOCK_NODAEMON (-3)	/* no daemon listening on the socket */
#define SOCK_OLD      (-4)	/* a daemon older than 1.9.0: one device only */

/* Global options. With --host, commands go to that host's wireviewd over
 * HTTP (writes signed with the shared secret) instead of the local socket. */
static const char *g_host;		/* "host[:port]", NULL = local */
static const char *g_secret_file;	/* --secret-file, else $WIREVIEW_SECRET */

/* --device: which device the commands address. Locally, every socket
 * connection selects g_sel_uid first (SELECT_DEVICE); with --host, the
 * device's UID goes into each request as deviceId. Unset: the daemon's
 * primary device. */
static const char *g_device;
static int     g_sel_set;
static uint8_t g_sel_uid[12];
static char    g_remote_uid[25];

/* --serial: read the device over its serial port, with no daemon or
 * module (see "Direct serial" below); --serial=PORT names the port. */
static int         g_serial;
static const char *g_serial_port;

/* Remote (--host) implementations, defined with the HTTP client below. */
static int http_command(const char *json);
static int remote_info(int build_only);
static int remote_read_config(void);
static void b64_encode(const uint8_t *in, size_t len, char *out);

/* Connect to the daemon socket. Returns the fd, SOCK_NODAEMON when no
 * daemon listens there (no socket, or nothing accepting on it), or
 * SOCK_FAIL. Prints why unless quiet, which only silences SOCK_NODAEMON. */
static int read_full(int fd, void *buf, size_t n);

/* SELECT_DEVICE g_sel_uid on a fresh connection fd. 0 if the daemon
 * took it, -1 otherwise. */
static int sock_select(int fd)
{
	uint8_t req[3 + 12] = { WCMD_SELECT_DEVICE, 12, 0 }, rh[3];

	memcpy(req + 3, g_sel_uid, 12);
	if (write(fd, req, sizeof(req)) != (ssize_t)sizeof(req) ||
	    read_full(fd, rh, 3) < 0 || rh[1] || rh[2])
		return -1;
	return rh[0] == RESP_OK ? 0 : -1;
}

static int sock_open(int quiet)
{
	int fd = socket(AF_UNIX, SOCK_STREAM, 0);
	if (fd < 0) {
		perror("socket");
		return SOCK_FAIL;
	}

	struct sockaddr_un addr = { .sun_family = AF_UNIX };
	strncpy(addr.sun_path, SOCK_PATH, sizeof(addr.sun_path) - 1);

	if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
		int rc = SOCK_FAIL;

		if (errno == ENOENT || errno == ECONNREFUSED) {
			rc = SOCK_NODAEMON;
			if (!quiet)
				fprintf(stderr, "wireviewctl: cannot connect to daemon at %s\n"
					"Is wireviewd running?\n", SOCK_PATH);
		} else {
			perror("connect");
		}
		close(fd);
		return rc;
	}

	/* Set 3 second timeout */
	struct timeval tv = { .tv_sec = 3 };
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

	if (g_sel_set && sock_select(fd) < 0) {
		fprintf(stderr, "wireviewctl: the device chosen with --device is not "
			"known to wireviewd any more\n");
		close(fd);
		return SOCK_FAIL;
	}
	return fd;
}

/* One request and its response, whatever the status. Returns 0 with
 * *status set and *resp_buf malloc'd (NUL-terminated past *resp_len, so a
 * text reply can be printed as is; free it), or SOCK_NODAEMON / SOCK_FAIL
 * from sock_open() (quiet as there) or a failed transfer (printed). */
static int sock_exchange(uint8_t cmd, const void *payload, uint16_t payload_len,
			 int quiet, uint8_t *status,
			 uint8_t **resp_buf, uint16_t *resp_len)
{
	*resp_buf = NULL;
	*resp_len = 0;

	int fd = sock_open(quiet);
	if (fd < 0)
		return fd;

	/* Send: [cmd:1][len:2 LE][payload] */
	uint8_t hdr[3] = { cmd, payload_len & 0xFF, payload_len >> 8 };
	if (write(fd, hdr, 3) != 3 ||
	    (payload_len > 0 && write(fd, payload, payload_len) != payload_len)) {
		perror("write");
		close(fd);
		return SOCK_FAIL;
	}

	/* Receive: [status:1][len:2 LE][data] */
	uint8_t rhdr[3];
	ssize_t n = 0, off = 0;
	while (off < 3) {
		n = read(fd, rhdr + off, 3 - off);
		if (n <= 0) {
			perror("read header");
			close(fd);
			return SOCK_FAIL;
		}
		off += n;
	}

	uint16_t rlen = rhdr[1] | (rhdr[2] << 8);

	uint8_t *data = calloc(1, (size_t)rlen + 1);
	if (!data) {
		close(fd);
		return SOCK_FAIL;
	}
	off = 0;
	while (off < rlen) {
		n = read(fd, data + off, rlen - off);
		if (n <= 0) {
			perror("read data");
			free(data);
			close(fd);
			return SOCK_FAIL;
		}
		off += n;
	}

	close(fd);
	*status = rhdr[0];
	*resp_buf = data;
	*resp_len = rlen;
	return 0;
}

/* Print why the daemon refused a privileged command. */
static void denied_message(void)
{
	fprintf(stderr, "wireviewctl: permission denied: this command needs root "
			"or membership of the 'wireview' group\n"
			"(sudo usermod -aG wireview $USER, no re-login needed, membership is checked per connection)\n");
}

/* Send request and receive response. Returns 0 on success, SOCK_DENIED if
 * the daemon refused a privileged command, SOCK_FAIL on any other failure
 * (both negative, so callers can test "< 0").
 * On success, *resp_buf is malloc'd and must be freed, *resp_len is set
 * (*resp_buf is NULL for an empty reply).
 * On failure, *resp_buf is NULL. */
static int sock_command(uint8_t cmd, const void *payload, uint16_t payload_len,
			uint8_t **resp_buf, uint16_t *resp_len)
{
	uint8_t status, *data;
	uint16_t rlen;

	*resp_buf = NULL;
	if (sock_exchange(cmd, payload, payload_len, 0, &status, &data, &rlen) < 0)
		return SOCK_FAIL;

	if (status == RESP_NOT_CONNECTED) {
		fprintf(stderr, "wireviewctl: device not connected\n");
		free(data);
		return SOCK_FAIL;
	}
	if (status == RESP_ERROR) {
		fprintf(stderr, "wireviewctl: command failed\n");
		free(data);
		return SOCK_FAIL;
	}
	if (status == RESP_DENIED) {
		denied_message();
		free(data);
		return SOCK_DENIED;
	}
	if (status != RESP_OK) {
		fprintf(stderr, "wireviewctl: unexpected status %u from wireviewd\n", status);
		free(data);
		return SOCK_FAIL;
	}

	if (rlen == 0) {
		free(data);
		data = NULL;
	}
	*resp_buf = data;
	*resp_len = rlen;
	return 0;
}

/* ---------- Device identity (edition) ---------- */

/* The device's vendor and product id (upstream's hardware revision, "EF05"
 * as /sensors writes it). One vendor so far, and four products this tool
 * knows: two of the Pro II family and two of the WireView II family, which
 * has its own sensor frame and config layout and no screen. */
#define WV_VENDOR_TG       0xEF
#define WV_PRODUCT_PRO2    0x05
#define WV_PRODUCT_NOCTUA  0x06
#define WV_PRODUCT_WV2     0x07
#define WV_PRODUCT_WV2_PH  0x08

/* What the fallbacks call a device whose edition is not known. */
#define WV_DEFAULT_NAME "WireView Pro II"

static const char *edition_name(uint8_t vendor, uint8_t product)
{
	if (vendor != WV_VENDOR_TG)
		return NULL;
	switch (product) {
	case WV_PRODUCT_PRO2:   return "WireView Pro II";
	case WV_PRODUCT_NOCTUA: return "WireView Pro II Noctua Edition";
	case WV_PRODUCT_WV2:    return "WireView II";
	case WV_PRODUCT_WV2_PH: return "WireView II Phanteks Edition";
	}
	return NULL;
}

/* A device of the WireView II family. */
static int is_wv2(uint8_t vendor, uint8_t product)
{
	return vendor == WV_VENDOR_TG &&
	       (product == WV_PRODUCT_WV2 || product == WV_PRODUCT_WV2_PH);
}

/* The WireView II's DeviceConfigStructV0, its only config layout. */
#define WV2_CONFIG_SIZE 52

/* A GET_DEVICE_INFO reply. */
struct wv_devinfo {
	uint8_t fw, cfg_ver;
	uint8_t uid[12];
	char    build[72];		/* "" if the device sent none */
	uint8_t vendor, product;
	int     product_reported;	/* 0: older daemon, EF05 assumed */
};

/*
 * [fw][cfg_ver][uid:12][build string, NUL-terminated][vendor][product].
 * Daemons before the Noctua Edition end at the NUL (or, older still, send
 * the build string without one); their device is a Pro II, since they
 * accept no other product, so vendor/product default to EF05 then.
 * Returns -1 if the reply is too short to hold the fixed part.
 */
static int parse_device_info(const uint8_t *d, size_t len, struct wv_devinfo *out)
{
	memset(out, 0, sizeof(*out));
	if (len < 14)
		return -1;
	out->fw = d[0];
	out->cfg_ver = d[1];
	memcpy(out->uid, d + 2, 12);

	const uint8_t *b = d + 14;
	size_t blen = len - 14, n = 0;
	while (n < blen && b[n] != 0)
		n++;
	snprintf(out->build, sizeof(out->build), "%.*s", (int)n, (const char *)b);

	out->vendor = WV_VENDOR_TG;
	out->product = WV_PRODUCT_PRO2;
	if (n < blen && blen - n - 1 >= 2) {
		out->vendor = b[n + 1];
		out->product = b[n + 2];
		out->product_reported = 1;
	}
	return 0;
}

/* Results of local_device_info() other than 0. */
#define DEVINFO_NO_DAEMON     (-1)
#define DEVINFO_NOT_CONNECTED (-2)
#define DEVINFO_ERROR         (-3)

static int read_full(int fd, void *buf, size_t n)
{
	size_t off = 0;
	while (off < n) {
		ssize_t r = read(fd, (uint8_t *)buf + off, n - off);
		if (r <= 0)
			return -1;
		off += (size_t)r;
	}
	return 0;
}

/* GET_DEVICE_INFO over the local socket without printing anything, for
 * callers that decide themselves what a failure means. */
static int local_device_info(struct wv_devinfo *out, int timeout_s)
{
	int fd = socket(AF_UNIX, SOCK_STREAM, 0);
	if (fd < 0)
		return DEVINFO_NO_DAEMON;
	struct sockaddr_un addr = { .sun_family = AF_UNIX };
	strncpy(addr.sun_path, SOCK_PATH, sizeof(addr.sun_path) - 1);
	struct timeval tv = { .tv_sec = timeout_s, .tv_usec = 0 };
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
	if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
		close(fd);
		return DEVINFO_NO_DAEMON;
	}
	if (g_sel_set && sock_select(fd) < 0) {
		close(fd);
		return DEVINFO_NOT_CONNECTED;
	}

	int rc = DEVINFO_ERROR;
	uint8_t hdr[3] = { WCMD_GET_DEVICE_INFO, 0, 0 };
	uint8_t rh[3], d[512];
	if (write(fd, hdr, 3) == 3 && read_full(fd, rh, 3) == 0) {
		size_t len = (size_t)(rh[1] | (rh[2] << 8));
		if (rh[0] == RESP_NOT_CONNECTED)
			rc = DEVINFO_NOT_CONNECTED;
		else if (rh[0] == RESP_OK && len <= sizeof(d) &&
			 read_full(fd, d, len) == 0 &&
			 parse_device_info(d, len, out) == 0)
			rc = 0;
	}
	close(fd);
	return rc;
}

/* ---------- Several devices: LIST_DEVICES, --device ---------- */

/* One LIST_DEVICES record (see wireviewd's list_devices_reply()). */
struct wv_listdev {
	uint8_t uid[12];
	char    uid_hex[25];
	int     index;
	int     state;		/* 0 connected, 1 serial handed over, 2 gone */
	int     flags;		/* bit 0 primary, 1 selected, 2 own hwmon instance */
	uint8_t vendor, product, fw, cfg_ver;
	char    usb_serial[17];
	char    tty[65];
	char    usb_path[17];
	char    build[41];
};

#define WV_LIST_MAX 32

static void get_field(char *out, const uint8_t *in, size_t n)
{
	size_t l = 0;

	while (l < n && in[l])
		l++;
	memcpy(out, in, l);
	out[l] = '\0';
}

/* Parse a LIST_DEVICES reply into out (at most max). Returns the number of
 * records, or -1 if the reply is malformed or of an unknown format. */
static int parse_device_list(const uint8_t *d, size_t len,
			     struct wv_listdev *out, int max)
{
	if (len < 3 || d[0] != 1 || d[2] < 156)
		return -1;
	size_t rs = d[2];
	int n = d[1];

	if (len < 3 + (size_t)n * rs)
		return -1;
	if (n > max)
		n = max;
	for (int i = 0; i < n; i++) {
		const uint8_t *r = d + 3 + (size_t)i * rs;
		struct wv_listdev *o = &out[i];

		memset(o, 0, sizeof(*o));
		memcpy(o->uid, r, 12);
		for (int k = 0; k < 12; k++)
			snprintf(o->uid_hex + k * 2, 3, "%02X", r[k]);
		o->index = r[12];
		o->state = r[13];
		o->vendor = r[14];
		o->product = r[15];
		o->fw = r[16];
		o->cfg_ver = r[17];
		o->flags = r[18];
		get_field(o->usb_serial, r + 20, 16);
		get_field(o->tty, r + 36, 64);
		get_field(o->usb_path, r + 100, 16);
		get_field(o->build, r + 116, 40);
	}
	return n;
}

/* LIST_DEVICES from the local daemon. Returns the count, SOCK_OLD for a
 * daemon that does not know the command, or SOCK_NODAEMON / SOCK_FAIL. */
static int list_devices(struct wv_listdev *out, int max, int quiet)
{
	uint8_t status, *data;
	uint16_t rlen;
	int saved = g_sel_set, rc;

	/* LIST needs no selection, and must not fail on a stale one. */
	g_sel_set = 0;
	rc = sock_exchange(WCMD_LIST_DEVICES, NULL, 0, quiet, &status, &data, &rlen);
	g_sel_set = saved;
	if (rc < 0)
		return rc;
	/* Before 1.9.0 the daemon answered an unknown command with
	 * RESP_ERROR, or RESP_NOT_CONNECTED while it had no device. */
	if (status != RESP_OK) {
		free(data);
		return SOCK_OLD;
	}
	rc = parse_device_list(data, rlen, out, max);
	free(data);
	if (rc < 0) {
		fprintf(stderr, "wireviewctl: malformed device list from wireviewd\n");
		return SOCK_FAIL;
	}
	return rc;
}

static int all_digits(const char *s)
{
	if (!*s)
		return 0;
	for (; *s; s++)
		if (*s < '0' || *s > '9')
			return 0;
	return 1;
}

static int ends_with_ci(const char *s, const char *suffix)
{
	size_t a = strlen(s), b = strlen(suffix);

	return b && a >= b && strcasecmp(s + a - b, suffix) == 0;
}

/*
 * The device spec names among l[0..n): an index ("0", "1"), a UID or USB
 * serial in full, or the end of one (at least 3 characters, "4E46"),
 * case-insensitive. Returns its position, -1 if none matches, -2 if the
 * spec fits more than one.
 */
static int match_device(const char *spec, const struct wv_listdev *l, int n)
{
	int found = -1;

	if (all_digits(spec) && strlen(spec) <= 2) {
		for (int i = 0; i < n; i++)
			if (l[i].index == atoi(spec))
				return i;
	}
	for (int i = 0; i < n; i++)
		if (strcasecmp(spec, l[i].uid_hex) == 0 ||
		    (l[i].usb_serial[0] && strcasecmp(spec, l[i].usb_serial) == 0))
			return i;
	if (strlen(spec) < 3)
		return -1;
	for (int i = 0; i < n; i++) {
		if (!ends_with_ci(l[i].uid_hex, spec) &&
		    !(l[i].usb_serial[0] && ends_with_ci(l[i].usb_serial, spec)))
			continue;
		if (found >= 0)
			return -2;
		found = i;
	}
	return found;
}

static const char *state_name(int state)
{
	return state == 0 ? "connected" : state == 1 ? "handed over" : "gone";
}

/* The hwmon directory whose uid attribute is uid_hex, into out; -1 if none. */
static int hwmon_dir_for_uid(const char *uid_hex, char *out, size_t cap);

/* The device table of "devices", also printed (to f) when a command
 * needs --device. */
static void print_device_list(FILE *f, const struct wv_listdev *l, int n)
{
	fprintf(f, "%-3s %-11s %-12s %-24s %-30s %-4s %-13s %-6s %s\n", "IDX", "STATE",
		"USB SERIAL", "UID", "EDITION", "FW", "PORT", "USB", "HWMON");
	for (int i = 0; i < n; i++) {
		const struct wv_listdev *d = &l[i];
		const char *ed = edition_name(d->vendor, d->product);
		char hw[PATH_MAX] = "-", fw[8];

		if (hwmon_dir_for_uid(d->uid_hex, hw, sizeof(hw)) == 0) {
			const char *b = strrchr(hw, '/');
			memmove(hw, b ? b + 1 : hw, strlen(b ? b + 1 : hw) + 1);
		}
		snprintf(fw, sizeof(fw), "%u", d->fw);
		fprintf(f, "%-3d %-11s %-12s %-24s %-30s %-4s %-13s %-6s %s%s\n",
			d->index, state_name(d->state),
			d->usb_serial[0] ? d->usb_serial : "-", d->uid_hex,
			ed ? ed : "unknown", fw, d->tty[0] ? d->tty : "-",
			d->usb_path[0] ? d->usb_path : "-", hw,
			d->flags & 1 ? "  (primary)" : "");
	}
}

static int remote_get_sensors(char *body, size_t cap);
struct wv_snap;
static int parse_remote(const char *hostport, const char *body,
			struct wv_snap *snaps, int max);

/* Resolve --device: locally against LIST_DEVICES (g_sel_uid), with
 * --host against the ids in that host's GET /sensors (g_remote_uid).
 * Returns 0, or 1 after printing why not. */
static int resolve_device(void);

/* Commands that change a device refuse to guess: with several devices
 * attached and no --device they print the list and return 1. 0 when the
 * target is clear (one device, --device given, or a daemon that drives
 * one device only). */
static int require_target(const char *op);

/* ---------- Subcommands ---------- */

/* Run a read-only command on every local device when several are attached
 * and no --device was given: a header line per device, a blank line between
 * them, as "sensors" prints. One device (or a daemon older than 1.9.0)
 * prints exactly as before. */
static int for_each_device(int (*one)(void))
{
	struct wv_listdev l[WV_LIST_MAX];
	int n, rc = 0;

	if (g_sel_set)
		return one();
	n = list_devices(l, WV_LIST_MAX, 1);
	if (n <= 1)
		return one();
	for (int i = 0; i < n; i++) {
		const char *ed = edition_name(l[i].vendor, l[i].product);

		printf("%sdevice: %d %s %s\n", i ? "\n" : "", l[i].index,
		       l[i].uid_hex, ed ? ed : "unknown");
		if (l[i].state == 2) {
			printf("state: %s\n", state_name(l[i].state));
			continue;
		}
		memcpy(g_sel_uid, l[i].uid, 12);
		g_sel_set = 1;
		fflush(stdout);
		if (one())
			rc = 1;
		fflush(stdout);
	}
	g_sel_set = 0;
	return rc;
}

/* What "info" prints for one device. */
static void print_devinfo(const struct wv_devinfo *di, int have_build)
{
	printf("firmware: %u\n", di->fw);
	printf("config_version: %u\n", di->cfg_ver);

	printf("uid: ");
	for (int i = 0; i < 12; i++)
		printf("%02x", di->uid[i]);
	printf("\n");

	if (have_build)
		printf("build: %s\n", di->build);

	const char *ed = edition_name(di->vendor, di->product);
	printf("product: %02X%02X%s\n", di->vendor, di->product,
	       di->product_reported ? "" : " (assumed: this wireviewd does not report it)");
	printf("edition: %s\n", ed ? ed : "unknown");
}

static int info_one(void)
{
	uint8_t *data = NULL;
	uint16_t len = 0;
	struct wv_devinfo di;

	if (sock_command(WCMD_GET_DEVICE_INFO, NULL, 0, &data, &len) < 0)
		return 1;

	if (parse_device_info(data, len, &di) < 0) {
		fprintf(stderr, "wireviewctl: unexpected response length %u\n", len);
		free(data);
		return 1;
	}
	free(data);
	print_devinfo(&di, len > 14);
	return 0;
}

static int ser_cmd_info(int build_only);

static int cmd_info(void)
{
	if (g_host)
		return remote_info(0);
	if (g_serial)
		return ser_cmd_info(0);
	return for_each_device(info_one);
}

static int parse_fault_mask(const char *s, uint16_t *out)
{
	char *end;
	unsigned long v;

	errno = 0;
	v = strtoul(s, &end, 16);
	if (errno || end == s || *end != '\0' || v > 0xFFFF) {
		fprintf(stderr, "wireviewctl: invalid fault mask '%s' (hex, 0-FFFF)\n", s);
		return -1;
	}
	*out = (uint16_t)v;
	return 0;
}

/*
 * The arguments name the bits to CLEAR (default FFFF = everything). On the
 * wire the firmware takes keep-masks: fault &= mask, so a set bit keeps a
 * fault and 0 clears all (the GUI sends ~(1 << fault) to clear one fault).
 * Payload is status_keep (u16 LE) then log_keep (u16 LE).
 */
static int cmd_clear_faults(const char *status_arg, const char *log_arg)
{
	uint16_t status_mask = 0xFFFF, log_mask = 0xFFFF;
	uint8_t *data = NULL;
	uint16_t len = 0;

	if (status_arg && parse_fault_mask(status_arg, &status_mask) < 0)
		return 1;
	if (log_arg && parse_fault_mask(log_arg, &log_mask) < 0)
		return 1;
	if (require_target("clear-faults"))
		return 1;

	uint16_t status_keep = (uint16_t)~status_mask;
	uint16_t log_keep = (uint16_t)~log_mask;

	if (g_host) {
		/* The HTTP clearFaults op takes the same keep-masks. */
		char json[96];
		snprintf(json, sizeof(json),
			 "{\"op\":\"clearFaults\",\"statusMask\":%u,\"logMask\":%u}",
			 status_keep, log_keep);
		if (http_command(json))
			return 1;
	} else {
		uint8_t payload[4] = {
			status_keep & 0xFF, status_keep >> 8,
			log_keep & 0xFF, log_keep >> 8,
		};
		if (sock_command(WCMD_CLEAR_FAULTS, payload, 4, &data, &len) < 0)
			return 1;
	}

	printf("faults cleared (status bits 0x%04X, log bits 0x%04X)\n",
	       status_mask, log_mask);
	free(data);
	return 0;
}

static int cmd_read_config(void)
{
	uint8_t *data = NULL;
	uint16_t len = 0;

	if (g_host)
		return remote_read_config();
	if (sock_command(WCMD_READ_CONFIG, NULL, 0, &data, &len) < 0)
		return 1;

	if (len < 2) {
		fprintf(stderr, "wireviewctl: empty config response\n");
		free(data);
		return 1;
	}

	/* First byte is config_version, rest is raw config */
	uint8_t cfg_ver = data[0];
	fprintf(stderr, "config_version: %u, size: %u bytes\n", cfg_ver, len - 1);

	for (uint16_t i = 1; i < len; i++)
		printf("%02x", data[i]);
	printf("\n");

	free(data);
	return 0;
}

static int cmd_write_config(const char *path)
{
	if (require_target("write-config"))
		return 1;

	FILE *f = fopen(path, "r");
	if (!f) {
		perror(path);
		return 1;
	}

	/* Read hex string from file */
	char hexbuf[2048];
	if (!fgets(hexbuf, sizeof(hexbuf), f)) {
		fprintf(stderr, "wireviewctl: empty config file\n");
		fclose(f);
		return 1;
	}
	fclose(f);

	/* Strip trailing whitespace */
	size_t slen = strlen(hexbuf);
	while (slen > 0 && (hexbuf[slen - 1] == '\n' || hexbuf[slen - 1] == '\r' ||
			     hexbuf[slen - 1] == ' '))
		hexbuf[--slen] = '\0';

	if (slen == 0 || slen % 2 != 0) {
		fprintf(stderr, "wireviewctl: invalid hex data (length %zu)\n", slen);
		return 1;
	}

	size_t nbytes = slen / 2;
	/* payload: [config_version:1][config_data] */
	/* Determine config version from data size: on the WireView Pro II
	 * 72 bytes for v0, 74 for v1, 96 for v2; on the WireView II 52 for
	 * v0. The daemon refuses a size that does not fit its device. */
	uint8_t cfg_ver;
	if (nbytes == 72 || nbytes == WV2_CONFIG_SIZE)
		cfg_ver = 0;
	else if (nbytes == 74)
		cfg_ver = 1;
	else if (nbytes == 96)
		cfg_ver = 2;
	else {
		fprintf(stderr, "wireviewctl: unexpected config size %zu bytes "
			"(expected 72 for v0, 74 for v1, or 96 for v2 on a WireView "
			"Pro II; 52 on a WireView II)\n", nbytes);
		return 1;
	}

	uint8_t *payload = malloc(1 + nbytes);
	if (!payload)
		return 1;

	payload[0] = cfg_ver;
	for (size_t i = 0; i < nbytes; i++) {
		unsigned int byte;
		if (sscanf(hexbuf + i * 2, "%2x", &byte) != 1) {
			fprintf(stderr, "wireviewctl: invalid hex at offset %zu\n", i * 2);
			free(payload);
			return 1;
		}
		payload[1 + i] = (uint8_t)byte;
	}

	if (g_host) {
		/* writeConfig takes the raw config bytes; the daemon knows the
		 * device's config version. */
		char json[64 + 4 * (96 / 3 + 1)];
		char b64[4 * (96 / 3 + 1) + 1];
		b64_encode(payload + 1, nbytes, b64);
		free(payload);
		snprintf(json, sizeof(json), "{\"op\":\"writeConfig\",\"data\":\"%s\"}", b64);
		if (http_command(json))
			return 1;
		printf("config written (%zu bytes, version %u)\n", nbytes, cfg_ver);
		return 0;
	}

	uint8_t *resp = NULL;
	uint16_t rlen = 0;
	int rc = sock_command(WCMD_WRITE_CONFIG, payload, 1 + nbytes, &resp, &rlen);
	free(payload);
	free(resp);

	if (rc < 0)
		return 1;

	printf("config written (%zu bytes, version %u)\n", nbytes, cfg_ver);
	return 0;
}

struct name_val {
	const char *name;
	uint8_t val;
};

static const struct name_val screen_cmds[] = {
	{ "main",    0xE0 },
	{ "simple",  0xE1 },
	{ "current", 0xE2 },
	{ "temp",    0xE3 },
	{ "status",  0xE4 },
	{ "same",    0xEF },
	{ "pause",   0xF0 },
	{ "resume",  0xF1 },
	{ NULL, 0 }
};

/* screen and nvm: one command byte, as WCMD_* over the socket or as
 * {"op":OP,"cmd":N} over HTTP. Returns 0 on success, 1 on failure. */
static int send_byte_command(uint8_t wcmd, const char *op, uint8_t val)
{
	if (require_target(op))
		return 1;
	if (g_host) {
		char json[64];
		snprintf(json, sizeof(json), "{\"op\":\"%s\",\"cmd\":%u}", op, val);
		return http_command(json);
	}

	uint8_t *resp = NULL;
	uint16_t rlen = 0;
	if (sock_command(wcmd, &val, 1, &resp, &rlen) < 0)
		return 1;
	free(resp);
	return 0;
}

static int cmd_screen(const char *name)
{
	const struct name_val *s = screen_cmds;

	while (s->name && strcmp(name, s->name) != 0)
		s++;
	if (!s->name) {
		fprintf(stderr, "wireviewctl: unknown screen command '%s'\n"
			"Valid: main, simple, current, temp, status, same, pause, resume\n", name);
		return 1;
	}
	/* The WireView II family has no screen; the daemon refuses the
	 * command, but says only that it failed. Over HTTP the daemon's
	 * refusal is all there is. */
	if (!g_host) {
		uint8_t *data = NULL;
		uint16_t len = 0;
		struct wv_devinfo di;

		if (sock_command(WCMD_GET_DEVICE_INFO, NULL, 0, &data, &len) < 0)
			return 1;
		int ok = parse_device_info(data, len, &di) == 0;
		free(data);
		if (ok && is_wv2(di.vendor, di.product)) {
			fprintf(stderr, "wireviewctl: the %s has no screen\n",
				edition_name(di.vendor, di.product));
			return 1;
		}
	}
	if (send_byte_command(WCMD_SCREEN_CMD, "screen", s->val))
		return 1;
	printf("screen: %s\n", name);
	return 0;
}

static const struct name_val nvm_cmds[] = {
	{ "load",              1 },
	{ "store",             2 },
	{ "reset",             3 },
	{ "load-cal",          4 },
	{ "store-cal",         5 },
	{ "load-cal-factory",  6 },
	{ "store-cal-factory", 7 },
	{ NULL, 0 }
};

static int cmd_nvm(const char *name)
{
	for (const struct name_val *s = nvm_cmds; s->name; s++) {
		if (strcmp(name, s->name) == 0) {
			if (send_byte_command(WCMD_NVM_CMD, "nvm", s->val))
				return 1;
			printf("nvm: %s\n", name);
			return 0;
		}
	}
	fprintf(stderr, "wireviewctl: unknown nvm command '%s'\n"
		"Valid: load, store, reset, load-cal, store-cal, "
		"load-cal-factory, store-cal-factory\n", name);
	return 1;
}

static int build_one(void)
{
	uint8_t *data = NULL;
	uint16_t len = 0;

	if (sock_command(WCMD_READ_BUILD, NULL, 0, &data, &len) < 0)
		return 1;

	if (len > 0)
		printf("build: %.*s\n", len, (char *)data);
	else
		printf("build: (empty)\n");

	free(data);
	return 0;
}

static int cmd_build(void)
{
	if (g_host)
		return remote_info(1);
	if (g_serial)
		return ser_cmd_info(1);
	return for_each_device(build_one);
}

static int cmd_bootloader(void)
{
	uint8_t *resp = NULL;
	uint16_t rlen = 0;

	if (require_target("bootloader"))
		return 1;
	if (sock_command(WCMD_ENTER_BOOTLOADER, NULL, 0, &resp, &rlen) < 0)
		return 1;

	free(resp);
	printf("device entering bootloader mode\n");
	return 0;
}

/* ---------- Firmware flashing (DFU via dfu-util) ---------- */

/* Where an image may land: the STM32's main flash, and no more than the
 * 4 MiB a .bin may hold either. */
#define FW_FLASH_BASE 0x08000000u
#define FW_FLASH_SIZE (4u * 1024 * 1024)

static int hex_nibble(char c)
{
	if (c >= '0' && c <= '9') return c - '0';
	if (c >= 'A' && c <= 'F') return c - 'A' + 10;
	if (c >= 'a' && c <= 'f') return c - 'a' + 10;
	return -1;
}

/*
 * Decode one Intel HEX record, t pointing at its ':' with trailing blanks
 * already stripped, into rec[]: count, address (2 bytes), type, data,
 * checksum. Returns the data byte count, or -1 with *why set when the
 * record has a non-hex character, an odd number of digits, fewer or more
 * bytes than its count says, or a checksum that does not bring the sum of
 * all its bytes to 0 mod 256.
 */
static int ihex_record(const char *t, uint8_t rec[260], const char **why)
{
	if (*t++ != ':') {
		*why = "not an Intel HEX record (no leading ':')";
		return -1;
	}
	size_t n = strlen(t);
	for (size_t i = 0; i < n; i++) {
		if (hex_nibble(t[i]) < 0) {
			*why = "invalid hex digit";
			return -1;
		}
	}
	if (n % 2) {
		*why = "odd number of hex digits";
		return -1;
	}
	if (n < 10) {
		*why = "record too short";
		return -1;
	}
	n /= 2;
	if (n > 260) {
		*why = "record longer than its byte count";
		return -1;
	}
	uint8_t sum = 0;
	for (size_t i = 0; i < n; i++) {
		rec[i] = (uint8_t)(hex_nibble(t[2 * i]) << 4 | hex_nibble(t[2 * i + 1]));
		sum += rec[i];
	}
	if (n < (size_t)rec[0] + 5) {
		*why = "record shorter than its byte count (truncated?)";
		return -1;
	}
	if (n > (size_t)rec[0] + 5) {
		*why = "record longer than its byte count";
		return -1;
	}
	if (sum != 0) {
		*why = "bad checksum";
		return -1;
	}
	return rec[0];
}

/*
 * Intel HEX into a flat image padded with 0xFF, in two passes: the first
 * checks every record up to the EOF record (which must be there) and finds
 * the address range, the second fills the image. Data must lie within the
 * flash window and no byte may be given twice; a data record may not run
 * past its 64 KiB segment. Start-address records (03, 05) are checked and
 * ignored: DFU does not use them. Errors name the file and line.
 */
static long load_ihex(FILE *f, const char *path, uint8_t **img_out, uint32_t *base_out)
{
	char line[600];		/* the longest record is 521 characters */
	uint8_t rec[260];
	uint32_t minaddr = 0xFFFFFFFFu, maxaddr = 0;
	uint8_t *img = NULL, *seen = NULL;
	size_t len = 0;
	int lineno = 0;
	const char *why = NULL;

	for (int pass = 0; pass < 2; pass++) {
		uint32_t upper = 0;
		int eof = 0;

		rewind(f);
		lineno = 0;
		while (!eof && fgets(line, sizeof(line), f)) {
			lineno++;
			size_t l = strlen(line);
			if (l == sizeof(line) - 1 && line[l - 1] != '\n' && !feof(f)) {
				why = "line too long";
				goto bad;
			}
			while (l && (line[l - 1] == '\n' || line[l - 1] == '\r' ||
				     line[l - 1] == ' ' || line[l - 1] == '\t'))
				line[--l] = '\0';
			const char *t = line;
			while (*t == ' ' || *t == '\t') t++;
			if (!*t)
				continue;

			int cnt = ihex_record(t, rec, &why);
			if (cnt < 0)
				goto bad;
			uint32_t addr = (uint32_t)rec[1] << 8 | rec[2];
			switch (rec[3]) {
			case 0: {
				if (cnt == 0)
					break;
				if (addr + (uint32_t)cnt > 0x10000) {
					why = "data record runs past its 64 KiB segment";
					goto bad;
				}
				uint32_t a = upper + addr;
				if (a < FW_FLASH_BASE || a - FW_FLASH_BASE > FW_FLASH_SIZE - (uint32_t)cnt) {
					why = "data outside the flash window 0x08000000-0x083FFFFF";
					goto bad;
				}
				if (pass == 0) {
					if (a < minaddr) minaddr = a;
					if (a + (uint32_t)cnt - 1 > maxaddr) maxaddr = a + (uint32_t)cnt - 1;
					break;
				}
				size_t off = a - minaddr;
				for (int i = 0; i < cnt; i++, off++) {
					uint8_t bit = (uint8_t)(1u << (off & 7));
					if (seen[off >> 3] & bit) {
						why = "data overlaps an earlier record";
						goto bad;
					}
					seen[off >> 3] |= bit;
					img[off] = rec[4 + i];
				}
				break;
			}
			case 1:
				if (cnt != 0) {
					why = "end-of-file record carries data";
					goto bad;
				}
				eof = 1;	/* anything after it is ignored */
				break;
			case 2:
			case 4:
				if (cnt != 2) {
					why = "address record must carry 2 bytes";
					goto bad;
				}
				upper = (uint32_t)rec[4] << 8 | rec[5];
				upper <<= rec[3] == 4 ? 16 : 4;
				break;
			case 3:
			case 5:
				if (cnt != 4) {
					why = "start-address record must carry 4 bytes";
					goto bad;
				}
				break;
			default:
				why = "unknown record type";
				goto bad;
			}
		}
		if (ferror(f)) {
			fprintf(stderr, "wireviewctl: %s: read error\n", path);
			goto fail;
		}
		if (!eof) {
			fprintf(stderr, "wireviewctl: %s: no end-of-file record after line %d "
				"(truncated file?)\n", path, lineno);
			goto fail;
		}
		if (pass == 0) {
			if (minaddr > maxaddr) {
				fprintf(stderr, "wireviewctl: %s: no data records\n", path);
				goto fail;
			}
			len = (size_t)(maxaddr - minaddr) + 1;
			img = malloc(len);
			seen = calloc(len / 8 + 1, 1);
			if (!img || !seen) {
				fprintf(stderr, "wireviewctl: out of memory\n");
				goto fail;
			}
			memset(img, 0xFF, len);
		}
	}
	free(seen);
	*img_out = img;
	*base_out = minaddr;
	return (long)len;

bad:
	fprintf(stderr, "wireviewctl: %s: line %d: %s\n", path, lineno, why);
fail:
	free(img);
	free(seen);
	return -1;
}

/* Load .hex (Intel HEX) or raw .bin into a flat image. Returns image length,
 * sets *base_out to the image base address (0x08000000 assumed for .bin) and
 * *version_out to the BuildStruct firmware version byte (-1 if unknown). */
static long load_firmware(const char *path, uint8_t **img_out, uint32_t *base_out,
			  int *version_out, char *build_out, size_t build_cap)
{
	FILE *f = fopen(path, "rb");
	if (!f) {
		fprintf(stderr, "wireviewctl: cannot open %s: %s\n", path, strerror(errno));
		return -1;
	}
	int c = fgetc(f);
	rewind(f);
	*version_out = -1;
	if (build_out && build_cap) build_out[0] = '\0';

	uint8_t *img = NULL;
	long len = -1;
	uint32_t base = FW_FLASH_BASE;

	if (c == ':') {
		len = load_ihex(f, path, &img, &base);
		if (len < 0) {
			fclose(f);
			return -1;
		}
	} else {
		fseek(f, 0, SEEK_END);
		len = ftell(f);
		rewind(f);
		if (len <= 0 || len >= 4L * 1024 * 1024) {
			fprintf(stderr, "wireviewctl: invalid firmware size\n");
			fclose(f);
			return -1;
		}
		img = malloc((size_t)len);
		if (!img || fread(img, 1, (size_t)len, f) != (size_t)len) {
			fprintf(stderr, "wireviewctl: read failed\n");
			free(img);
			fclose(f);
			return -1;
		}
	}
	fclose(f);

	/* BuildStruct: version byte at image+194, 32-byte build string at +227. */
	if (len > 194 + 1)
		*version_out = img[194];
	if (build_out && build_cap && len > 227 + 32) {
		size_t n = 0;
		while (n < 32 && n + 1 < build_cap && img[227 + n] != 0) {
			build_out[n] = (char)img[227 + n];
			n++;
		}
		build_out[n] = '\0';
	}

	*img_out = img;
	*base_out = base;
	return len;
}

/* ---------- Flash gates: product and build checks ---------- */

/*
 * The BuildStruct at image offset 192, as upstream reads it: vendor id
 * (+0), product id (+1), firmware version (+2), product name (+3, 32
 * bytes), build string (+35, 32 bytes).
 */
#define BS_OFF     192
#define BS_NAME    (BS_OFF + 3)
#define BS_BUILD   (BS_OFF + 35)

struct fw_ident {
	int     known;		/* the image is long enough to hold the ids */
	uint8_t vendor, product;
	int     version;
	char    name[33];
	char    build[33];
};

static void copy_field(char *out, const uint8_t *in, size_t n)
{
	size_t i = 0;
	for (; i < n && in[i] != 0; i++)
		out[i] = (in[i] >= 0x20 && in[i] < 0x7F) ? (char)in[i] : '?';
	out[i] = '\0';
}

static void fw_image_ident(const uint8_t *img, long len, struct fw_ident *id)
{
	memset(id, 0, sizeof(*id));
	id->version = -1;
	if (len <= BS_OFF + 2)
		return;
	id->known = 1;
	id->vendor = img[BS_OFF];
	id->product = img[BS_OFF + 1];
	id->version = img[BS_OFF + 2];
	if (len >= BS_NAME + 32)
		copy_field(id->name, img + BS_NAME, 32);
	if (len >= BS_BUILD + 32)
		copy_field(id->build, img + BS_BUILD, 32);
}

/*
 * The build time in a build string such as "TG-WV-PRO2-FW_20260902_0741",
 * as upstream's TryParseBuildTimestamp finds it: the first match of
 * _(\d{8})_(\d{4})(?!\d), read as yyyyMMdd HHmm, which must be a real
 * date and time or the string has none. *out is yyyyMMddHHmm as a number,
 * so two of them compare in time order. Returns 1 if found.
 */
static int parse_build_time(const char *s, long long *out)
{
	static const int mdays[12] = { 31, 29, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };

	if (!s)
		return 0;
	for (size_t i = 0; s[i]; i++) {
		const char *p = s + i;
		int ok = p[0] == '_';
		for (int k = 1; ok && k <= 8; k++)
			ok = p[k] >= '0' && p[k] <= '9';
		ok = ok && p[9] == '_';
		for (int k = 10; ok && k <= 13; k++)
			ok = p[k] >= '0' && p[k] <= '9';
		ok = ok && !(p[14] >= '0' && p[14] <= '9');
		if (!ok)
			continue;

		/* The first match decides, as Regex.Match does. */
		long long v = 0;
		for (int k = 1; k <= 13; k++)
			if (k != 9)
				v = v * 10 + (p[k] - '0');
		int year = (int)(v / 100000000), mon = (int)(v / 1000000 % 100);
		int day = (int)(v / 10000 % 100), hour = (int)(v / 100 % 100);
		int min = (int)(v % 100);
		int leap = (year % 4 == 0 && year % 100 != 0) || year % 400 == 0;
		if (year < 1 || mon < 1 || mon > 12 || day < 1 || day > mdays[mon - 1] ||
		    (mon == 2 && day == 29 && !leap) || hour > 23 || min > 59)
			return 0;
		*out = v;
		return 1;
	}
	return 0;
}

/* Upstream's FirmwareProductIdAliases: the firmware product a device takes.
 * The Noctua Edition (EF06) runs the Pro II image (product 05). */
static const struct { uint8_t vendor, product, fw_product; } fw_product_aliases[] = {
	{ WV_VENDOR_TG, WV_PRODUCT_NOCTUA, WV_PRODUCT_PRO2 },
};

static uint8_t fw_product_for(uint8_t vendor, uint8_t product)
{
	for (size_t i = 0; i < sizeof(fw_product_aliases) / sizeof(fw_product_aliases[0]); i++)
		if (fw_product_aliases[i].vendor == vendor && fw_product_aliases[i].product == product)
			return fw_product_aliases[i].fw_product;
	return product;
}

/* Images built before this do not know the Noctua Edition. */
#define NOCTUA_FIRST_BUILD 202609020000LL

/*
 * Image against device, as upstream's CompareBundledFirmwareToDevice: the
 * version byte first; the same version, then the build time. Either build
 * time missing (with the versions equal) or a version missing leaves it
 * unknown.
 */
enum fw_cmp { FW_OLDER = -1, FW_SAME = 0, FW_NEWER = 1, FW_CMP_UNKNOWN = 2 };

static enum fw_cmp fw_compare(int img_ver, const char *img_build,
			      int dev_ver, const char *dev_build)
{
	long long ti, td;

	if (img_ver < 0 || dev_ver < 0)
		return FW_CMP_UNKNOWN;
	if (img_ver != dev_ver)
		return img_ver > dev_ver ? FW_NEWER : FW_OLDER;
	if (!parse_build_time(img_build, &ti) || !parse_build_time(dev_build, &td))
		return FW_CMP_UNKNOWN;
	return ti > td ? FW_NEWER : ti < td ? FW_OLDER : FW_SAME;
}

/* What the gates make of an image for a device. The ones from FV_SAME on
 * refuse the flash unless --force is given. */
enum flash_verdict {
	FV_NEWER,		/* a newer build: the usual confirmation */
	FV_UNKNOWN,		/* builds not comparable: confirmation plus a warning */
	FV_NO_DEVICE,		/* device not reachable: the gates cannot run */
	FV_SAME,		/* the device already runs this build */
	FV_OLDER,		/* a downgrade */
	FV_WRONG_PRODUCT,	/* the image is for another product */
	FV_PRE_NOCTUA,		/* a Noctua Edition, an image older than its support */
};

static int flash_refused(enum flash_verdict v)
{
	return v >= FV_SAME;
}

/*
 * The flash gates, pure so they can be tested exhaustively. dev is NULL when
 * the device cannot be reached through the daemon. The product gate needs
 * the image vendor to be the device's and the image product to be the
 * device's product after the alias; an image too short to carry ids fails
 * it. A Noctua Edition device also needs an image built on or after
 * 2026-09-02 (a build string without a date fails that too), since the
 * alias lets older Pro II images through that do not know the edition.
 */
static enum flash_verdict flash_verdict(const struct fw_ident *img,
					const struct wv_devinfo *dev)
{
	long long t;

	if (!dev)
		return FV_NO_DEVICE;
	if (!img->known || img->vendor != dev->vendor ||
	    img->product != fw_product_for(dev->vendor, dev->product))
		return FV_WRONG_PRODUCT;
	if (dev->vendor == WV_VENDOR_TG && dev->product == WV_PRODUCT_NOCTUA &&
	    (!parse_build_time(img->build, &t) || t < NOCTUA_FIRST_BUILD))
		return FV_PRE_NOCTUA;
	switch (fw_compare(img->version, img->build, dev->fw, dev->build)) {
	case FW_NEWER: return FV_NEWER;
	case FW_SAME:  return FV_SAME;
	case FW_OLDER: return FV_OLDER;
	default:       return FV_UNKNOWN;
	}
}

static const char *const devinfo_reasons[] = {
	[-DEVINFO_NO_DAEMON]     = "wireviewd is not reachable",
	[-DEVINFO_NOT_CONNECTED] = "wireviewd has no device connected (already in the bootloader?)",
	[-DEVINFO_ERROR]         = "wireviewd gave no device info",
};

/*
 * Print the device against the image and the verdict, then decide: 0 to go
 * on to the confirmation, 1 when a gate refuses and force is not set.
 * dev_rc is local_device_info()'s result, dev valid only when it is 0.
 */
static int flash_check(const struct fw_ident *img, int dev_rc,
		       const struct wv_devinfo *dev, int force)
{
	const struct wv_devinfo *d = dev_rc == 0 ? dev : NULL;
	enum flash_verdict v = flash_verdict(img, d);
	long long t;

	if (d) {
		const char *ed = edition_name(d->vendor, d->product);
		printf("device:  %s (%02X%02X%s), firmware v%02u, build %s\n",
		       ed ? ed : "unknown edition", d->vendor, d->product,
		       d->product_reported ? "" : ", assumed", d->fw,
		       d->build[0] ? d->build : "unknown");
	} else {
		printf("device:  unknown: %s\n", devinfo_reasons[-dev_rc]);
	}
	if (img->known)
		printf("image:   %s (%02X%02X), firmware v%02d, build %s\n",
		       img->name[0] ? img->name : "unnamed", img->vendor, img->product,
		       img->version, img->build[0] ? img->build : "unknown");
	else
		printf("image:   no BuildStruct (too short to carry a product id)\n");

	const char *why = NULL;
	switch (v) {
	case FV_NEWER:
		printf("verdict: newer: the image is newer than the device firmware\n");
		break;
	case FV_UNKNOWN:
		printf("verdict: unknown: the builds cannot be compared\n");
		if (!parse_build_time(img->build, &t))
			printf("warning: the image build string has no _yyyyMMdd_HHmm date\n");
		if (!parse_build_time(d->build, &t))
			printf("warning: the device build string has no _yyyyMMdd_HHmm date\n");
		printf("warning: check yourself that the image is not older than the device firmware\n");
		break;
	case FV_NO_DEVICE:
		printf("verdict: unknown: cannot verify the image against the device\n"
		       "warning: flash only an image made for this device\n");
		break;
	case FV_SAME:
		printf("verdict: same: the device already runs this build\n");
		why = "the device already runs this build";
		break;
	case FV_OLDER:
		printf("verdict: older: the image is older than the device firmware\n");
		why = "the image is older than the device firmware";
		break;
	case FV_WRONG_PRODUCT:
		if (img->known)
			printf("verdict: wrong product: the image is for %02X%02X, the device "
			       "(%02X%02X) takes %02X%02X\n", img->vendor, img->product,
			       d->vendor, d->product, d->vendor,
			       fw_product_for(d->vendor, d->product));
		else
			printf("verdict: wrong product: the image carries no product id\n");
		why = "the image is not made for this device";
		break;
	case FV_PRE_NOCTUA:
		if (parse_build_time(img->build, &t))
			printf("verdict: too old: the image was built before 2026-09-02 and "
			       "does not know the Noctua Edition\n");
		else
			printf("verdict: too old: the image build string has no date, so it "
			       "may predate Noctua Edition support (2026-09-02)\n");
		why = "the image may not support the Noctua Edition";
		break;
	}

	if (!flash_refused(v))
		return 0;
	if (force) {
		printf("--force: flashing anyway\n");
		return 0;
	}
	fflush(stdout);	/* the summary before the refusal */
	fprintf(stderr, "wireviewctl: refusing to flash: %s (--force overrides)\n", why);
	return 1;
}

/* STM32 DFU bootloaders dfu-util lists: at USB port path usb_path if
 * given ("Found DFU: [0483:df11] ... path=\"3-4\" ..."), else anywhere.
 * Returns how many. */
static int dfu_devices(const char *usb_path)
{
	FILE *p = popen("dfu-util -l 2>/dev/null", "r");
	if (!p) return 0;
	char line[512], want[48];
	char seen[8][64];
	int found = 0;

	/* dfu-util prints one line per alt setting (flash, option bytes, OTP,
	 * ...), so count distinct USB port paths, not lines. */
	snprintf(want, sizeof(want), "path=\"%s\"", usb_path ? usb_path : "");
	while (fgets(line, sizeof(line), p)) {
		if (!strstr(line, "[0483:df11]") || (usb_path && !strstr(line, want)))
			continue;
		char key[64] = "";
		const char *ps = strstr(line, "path=\"");
		if (ps) {
			ps += 6;
			size_t n = strcspn(ps, "\"");
			if (n >= sizeof(key)) n = sizeof(key) - 1;
			memcpy(key, ps, n);
			key[n] = 0;
		}
		int dup = 0;
		for (int i = 0; i < found && i < 8; i++)
			if (strcmp(seen[i], key) == 0) { dup = 1; break; }
		if (!dup) {
			if (found < 8) strcpy(seen[found], key);
			found++;
		}
	}
	pclose(p);
	return found;
}

/* The USB port path of the only STM32 DFU bootloader attached, into out.
 * 0 on success, -1 if none or several. Without the daemon the target's port
 * is not known, and dfu-util -d alone also counts other DFU-capable devices
 * (a Coral Edge TPU in DFU mode, for one), so flash pins the port this way. */
static int dfu_single_path(char *out, size_t outsz)
{
	if (dfu_devices(NULL) != 1)
		return -1;
	FILE *p = popen("dfu-util -l 2>/dev/null", "r");
	if (!p) return -1;
	char line[512];
	int rc = -1;
	while (fgets(line, sizeof(line), p)) {
		const char *ps;
		if (rc == 0 || !strstr(line, "[0483:df11]") || !(ps = strstr(line, "path=\"")))
			continue;
		ps += 6;
		size_t n = strcspn(ps, "\"");
		if (n == 0 || n >= outsz)
			continue;
		memcpy(out, ps, n);
		out[n] = 0;
		rc = 0;
	}
	pclose(p);
	return rc;
}

/* The device flash addresses, from the daemon's list: the --device one,
 * else the only connected one. 0 with *out filled, -1 if not known (no
 * daemon, an older one, or no device connected). */
static int flash_target(struct wv_listdev *out)
{
	struct wv_listdev l[WV_LIST_MAX];
	int n = list_devices(l, WV_LIST_MAX, 1), pick = -1;

	for (int i = 0; i < n; i++) {
		if (g_sel_set ? memcmp(l[i].uid, g_sel_uid, 12) == 0 : l[i].state != 2) {
			if (pick >= 0 && !g_sel_set)
				return -1;
			pick = i;
		}
	}
	if (pick < 0)
		return -1;
	*out = l[pick];
	return 0;
}

/* Firmware image bundled with the wireview-hwmon package ("make install"
 * and all distro packages place it here; the Nix package passes its store
 * path with -D). Used when "flash" is given no file argument, so
 * "wireviewctl flash -y" is a complete headless update. */
#ifndef DEFAULT_FIRMWARE_PATH
#define DEFAULT_FIRMWARE_PATH "/usr/share/wireview/TG-WV-PRO2-FW.hex"
#endif

/*
 * yes skips the confirmation prompt; force overrides the product and build
 * gates. Neither implies the other.
 */
static int cmd_flash(const char *path, int yes, int force)
{
	/* Validate the image first: a corrupted file fails here, before
	 * anything runs or reaches the device. */
	uint8_t *img = NULL;
	uint32_t base = 0;
	int version = -1;	/* fw_image_ident() reads the BuildStruct */
	long len = load_firmware(path, &img, &base, &version, NULL, 0);
	if (len < 0)
		return 1;

	printf("firmware image: %s (%ld bytes, base 0x%08X)\n", path, len, base);

	/* The gates: only GET_DEVICE_INFO goes to the daemon before them, and
	 * nothing to the device. */
	if (require_target("flash")) {
		free(img);
		return 1;
	}

	struct fw_ident id;
	struct wv_devinfo dev;
	fw_image_ident(img, len, &id);
	int dev_rc = local_device_info(&dev, 3);
	if (flash_check(&id, dev_rc, &dev, force)) {
		free(img);
		return 1;
	}

	/* The USB port of the target: its bootloader appears on the same
	 * port, and dfu-util is pointed there (-p), so no other STM32
	 * bootloader on the system is ever taken for it. */
	struct wv_listdev target;
	const char *usb_path = NULL;
	if (flash_target(&target) == 0) {
		const char *ed = edition_name(target.vendor, target.product);

		if (target.usb_path[0])
			usb_path = target.usb_path;
		printf("target: %s %s, USB serial %s, USB port %s\n",
		       ed ? ed : "WireView", target.uid_hex,
		       target.usb_serial[0] ? target.usb_serial : "unknown",
		       usb_path ? usb_path : "unknown");
	}
	if (!usb_path && dfu_devices(NULL) > 1) {
		fprintf(stderr, "wireviewctl: several DFU bootloaders are attached and the "
			"target's USB port is not known; unplug the others\n");
		free(img);
		return 1;
	}

	if (system("dfu-util --version >/dev/null 2>&1") != 0) {
		fprintf(stderr, "wireviewctl: dfu-util not found; install the dfu-util package\n");
		free(img);
		return 1;
	}

	if (!yes) {
		printf("Unofficial tool, not affiliated with Thermal Grizzly: flash at your own risk.\n"
		       "Flash this image to the device? Do not power off during the update. [y/N] ");
		fflush(stdout);
		char answer[8];
		if (!fgets(answer, sizeof(answer), stdin)
		    || (answer[0] != 'y' && answer[0] != 'Y')) {
			fprintf(stderr, "aborted\n");
			free(img);
			return 1;
		}
	}

	if (!dfu_devices(usb_path)) {
		uint8_t *resp = NULL;
		uint16_t rlen = 0;
		printf("entering bootloader...\n");
		int rc = sock_command(WCMD_ENTER_BOOTLOADER, NULL, 0, &resp, &rlen);
		free(resp);
		if (rc == SOCK_DENIED) {
			free(img);
			return 1;
		}
		if (rc < 0)
			fprintf(stderr, "warning: could not reach wireviewd; waiting for a "
					"manually started DFU bootloader\n");

		int waited = 0;
		while (!dfu_devices(usb_path) && waited < 25) {
			sleep(1);
			waited++;
		}
		if (!dfu_devices(usb_path)) {
			fprintf(stderr, "wireviewctl: DFU bootloader (0483:df11) did not appear%s%s; "
					"check the udev rules and connection\n",
				usb_path ? " on USB port " : "", usb_path ? usb_path : "");
			free(img);
			return 1;
		}
	}

	static char found_path[48];
	if (!usb_path && dfu_single_path(found_path, sizeof(found_path)) == 0) {
		usb_path = found_path;
		printf("bootloader on USB port %s\n", usb_path);
	}

	char tmp[] = "/tmp/wireviewctl-fw-XXXXXX";
	int fd = mkstemp(tmp);
	if (fd < 0 || write(fd, img, (size_t)len) != (ssize_t)len) {
		fprintf(stderr, "wireviewctl: temp file write failed\n");
		if (fd >= 0) { close(fd); unlink(tmp); }
		free(img);
		return 1;
	}
	close(fd);
	free(img);

	char cmd[512], port_opt[48] = "";
	if (usb_path)
		snprintf(port_opt, sizeof(port_opt), " -p %s", usb_path);
	snprintf(cmd, sizeof(cmd),
		 "dfu-util -d 0483:df11%s -a 0 -s 0x%08X:leave -D %s 2>&1",
		 port_opt, base, tmp);
	printf("running: %s\n", cmd);

	/* dfu-util exits non-zero when the device detaches right after ":leave"
	 * even though the download finished; scan its output for the success
	 * marker instead of trusting the exit code. */
	FILE *proc = popen(cmd, "r");
	if (!proc) {
		fprintf(stderr, "wireviewctl: failed to run dfu-util\n");
		unlink(tmp);
		return 1;
	}
	char line[512];
	int downloaded = 0;
	while (fgets(line, sizeof(line), proc)) {
		fputs(line, stdout);
		if (strstr(line, "File downloaded successfully"))
			downloaded = 1;
	}
	int rc = pclose(proc);
	unlink(tmp);

	if (downloaded) {
		printf("flash complete; the device is rebooting into the new firmware\n");
		return 0;
	}
	fprintf(stderr, "wireviewctl: flash failed (dfu-util exit status %d)\n", rc);
	return 1;
}

/* ---------- Sensors (sysfs, no daemon needed) ---------- */

/* A wireview_hwmon instance's hwmon name: "wireview" for instance 0,
 * "wireview<N>" for the others. */
static int is_wireview_name(const char *name)
{
	if (strncmp(name, "wireview", 8) != 0)
		return 0;
	for (name += 8; *name; name++)
		if (*name < '0' || *name > '9')
			return 0;
	return 1;
}

/* The wireview hwmon directories, one per device, into dirs (at most
 * max); returns how many. $WIREVIEW_HWMON_PATH names the directories to
 * use instead of scanning /sys/class/hwmon (colon-separated), so the
 * sysfs readers can be tested against a fake tree. */
static int find_hwmon_paths(char dirs[][PATH_MAX], int max)
{
	const char *env = getenv("WIREVIEW_HWMON_PATH");
	int n = 0;

	if (env && env[0]) {
		char list[4096];
		char *save = NULL;

		snprintf(list, sizeof(list), "%s", env);
		for (char *t = strtok_r(list, ":", &save); t && n < max;
		     t = strtok_r(NULL, ":", &save)) {
			char namepath[PATH_MAX];
			snprintf(namepath, sizeof(namepath), "%s/name", t);
			if (access(namepath, R_OK) == 0)
				snprintf(dirs[n++], PATH_MAX, "%s", t);
		}
		return n;
	}

	DIR *dir = opendir("/sys/class/hwmon");
	if (!dir)
		return 0;

	struct dirent *ent;
	while ((ent = readdir(dir)) != NULL && n < max) {
		if (ent->d_name[0] == '.')
			continue;

		char namepath[PATH_MAX];
		snprintf(namepath, sizeof(namepath), "/sys/class/hwmon/%s/name", ent->d_name);

		FILE *f = fopen(namepath, "r");
		if (!f)
			continue;

		char name[64];
		if (fgets(name, sizeof(name), f)) {
			name[strcspn(name, "\n")] = '\0';
			if (is_wireview_name(name))
				snprintf(dirs[n++], PATH_MAX, "/sys/class/hwmon/%s", ent->d_name);
		}
		fclose(f);
	}
	closedir(dir);
	return n;
}

/* First line of dir/attr, newline stripped; "" and -1 if unreadable
 * (the module answers ENODATA for the identity of an unbound instance). */
static int read_sysfs_str(const char *dir, const char *attr, char *out, size_t cap)
{
	char path[PATH_MAX];
	FILE *f;

	out[0] = '\0';
	snprintf(path, sizeof(path), "%s/%s", dir, attr);
	f = fopen(path, "r");
	if (!f)
		return -1;
	if (!fgets(out, (int)cap, f)) {
		out[0] = '\0';
		fclose(f);
		return -1;
	}
	fclose(f);
	out[strcspn(out, "\n")] = '\0';
	return 0;
}

/* The wireview_hwmon instance behind a hwmon directory: N of platform
 * device "wireview_hwmon.N", 0 for "wireview_hwmon" and for a directory
 * without a device link (an older module, or a test tree). */
static int hwmon_instance(const char *dir)
{
	char link[PATH_MAX], real[PATH_MAX];
	const char *b, *dot;

	snprintf(link, sizeof(link), "%s/device", dir);
	if (!realpath(link, real))
		return 0;
	b = strrchr(real, '/');
	b = b ? b + 1 : real;
	dot = strchr(b, '.');
	return dot && strncmp(b, "wireview_hwmon", 14) == 0 ? atoi(dot + 1) : 0;
}

static int hwmon_dir_for_uid(const char *uid_hex, char *out, size_t cap)
{
	char dirs[32][PATH_MAX], uid[40];
	int n = find_hwmon_paths(dirs, 32);

	for (int i = 0; i < n; i++)
		if (read_sysfs_str(dirs[i], "uid", uid, sizeof(uid)) == 0 &&
		    strcasecmp(uid, uid_hex) == 0) {
			snprintf(out, cap, "%s", dirs[i]);
			return 0;
		}
	return -1;
}

/* long long: energy1_input in microjoules overflows a 32-bit long in minutes. */
static int read_sysfs_int(const char *hwmon, const char *attr, long long *val)
{
	char path[PATH_MAX];
	snprintf(path, sizeof(path), "%s/%s", hwmon, attr);

	FILE *f = fopen(path, "r");
	if (!f)
		return -1;

	int rc = (fscanf(f, "%lld", val) == 1) ? 0 : -1;
	fclose(f);
	return rc;
}

#define WV_MAXDEV   32
#define WV_MAXHOST  32
#define WV_NALARM   12

/*
 * One device's readings, in hwmon sysfs units (mV, mA, uW, m°C, uJ). Filled
 * from local sysfs by read_local() or from a remote GET /sensors by
 * parse_remote(); "sensors", "sensors --json" and "top" all print from it.
 * Bit i of a have_* mask marks index i as present.
 */
struct wv_snap {
	char      source[72];   /* "local" or "host[:port]" */
	int       instance;     /* local: wireview_hwmon instance, the index */
	char      name[40];     /* edition name, WV_DEFAULT_NAME if unknown */
	char      hwrev[8];     /* vendor+product as hex, "EF06"; "" if unknown */
	char      fw[12];       /* firmware version, "" if unknown */
	char      uid[28];      /* device UID, uppercase hex, "" if unknown */
	char      build[72];    /* firmware build string, "" if unknown */
	int       ok;           /* readings present (local: sysfs data is fresh) */
	long long in_mv[8];     unsigned have_in;     /* pins 1-6, average, vdd */
	long long curr_ma[7];   unsigned have_curr;   /* pins 1-6, total */
	long long power_uw[7];  unsigned have_power;  /* total, pins 1-6 */
	long long temp_mc[4];   unsigned have_temp;   /* in, out, ext 1, ext 2 */
	long long energy_uj;    int have_energy;
	int       fan;          /* duty %, -1 if unavailable */
	int       psu_cap_w;    /* PSU cap in W, 0 if unknown, -1 if unavailable */
	unsigned  fault_status, fault_log;
	int       have_fault_status, have_fault_log;
	signed char alarm[WV_NALARM];  /* 0/1, -1 if the attribute is absent */
};

static const char *const in_labels[8] = {
	"pin1_voltage_mv", "pin2_voltage_mv", "pin3_voltage_mv",
	"pin4_voltage_mv", "pin5_voltage_mv", "pin6_voltage_mv",
	"avg_voltage_mv", "vdd_mv"
};
static const char *const curr_labels[7] = {
	"pin1_current_ma", "pin2_current_ma", "pin3_current_ma",
	"pin4_current_ma", "pin5_current_ma", "pin6_current_ma",
	"total_current_ma"
};
static const char *const power_labels[7] = {
	"total_power_uw",
	"pin1_power_uw", "pin2_power_uw", "pin3_power_uw",
	"pin4_power_uw", "pin5_power_uw", "pin6_power_uw"
};
static const char *const temp_labels[4] = {
	"temp_onboard_in_mc", "temp_onboard_out_mc",
	"temp_external1_mc", "temp_external2_mc"
};
/* hwmon alarm attributes and the alarm_<name> lines they print as. */
static const struct { const char *attr, *name; } alarm_attrs[WV_NALARM] = {
	{ "temp1_alarm", "temp_onboard_in" },   { "temp2_alarm", "temp_onboard_out" },
	{ "temp3_alarm", "temp_external1" },    { "temp4_alarm", "temp_external2" },
	{ "curr1_alarm", "pin1_current" },      { "curr2_alarm", "pin2_current" },
	{ "curr3_alarm", "pin3_current" },      { "curr4_alarm", "pin4_current" },
	{ "curr5_alarm", "pin5_current" },      { "curr6_alarm", "pin6_current" },
	{ "curr7_alarm", "total_current" },     { "power1_alarm", "total_power" },
};

/* Best-effort: ask the daemon (if running) for the local device's firmware
 * version, UID, build string and, from a daemon that reports it, the
 * edition; sysfs has none of these. Silent on any failure so it never
 * disturbs the TUI or the JSON output. */
static void get_local_info(struct wv_snap *s)
{
	struct wv_devinfo di;

	if (local_device_info(&di, 1) != 0)
		return;
	snprintf(s->fw, sizeof(s->fw), "%u", di.fw);
	for (int i = 0; i < 12; i++)
		snprintf(s->uid + i * 2, 3, "%02X", di.uid[i]);
	snprintf(s->build, sizeof(s->build), "%s", di.build);
	if (di.product_reported) {
		const char *ed = edition_name(di.vendor, di.product);
		snprintf(s->hwrev, sizeof(s->hwrev), "%02X%02X", di.vendor, di.product);
		if (ed)
			snprintf(s->name, sizeof(s->name), "%s", ed);
	}
}

/* Read every attribute the module exposes. Newer modules publish pwm1,
 * power1_cap, energy1_input and *_alarm; older ones only fan1_input and
 * psu_cap, so each new attribute falls back to its old counterpart. */
static void read_local_at(const char *hwmon, struct wv_snap *s)
{
	memset(s, 0, sizeof(*s));
	snprintf(s->source, sizeof(s->source), "local");
	snprintf(s->name, sizeof(s->name), WV_DEFAULT_NAME);

	long long v;
	char a[24];
	for (int i = 0; i < 8; i++) {
		snprintf(a, sizeof(a), "in%d_input", i);
		if (read_sysfs_int(hwmon, a, &v) == 0) {
			s->in_mv[i] = v;
			s->have_in |= 1u << i;
		}
	}
	for (int i = 0; i < 7; i++) {
		snprintf(a, sizeof(a), "curr%d_input", i + 1);
		if (read_sysfs_int(hwmon, a, &v) == 0) {
			s->curr_ma[i] = v;
			s->have_curr |= 1u << i;
		}
		snprintf(a, sizeof(a), "power%d_input", i + 1);
		if (read_sysfs_int(hwmon, a, &v) == 0) {
			s->power_uw[i] = v;
			s->have_power |= 1u << i;
		}
	}
	for (int i = 0; i < 4; i++) {
		snprintf(a, sizeof(a), "temp%d_input", i + 1);
		if (read_sysfs_int(hwmon, a, &v) == 0) {
			s->temp_mc[i] = v;
			s->have_temp |= 1u << i;
		}
	}

	/* Fan duty: pwm1 is 0-255; fan1_input (deprecated) is the duty in % */
	s->fan = -1;
	if (read_sysfs_int(hwmon, "pwm1", &v) == 0)
		s->fan = (int)((v * 100 + 127) / 255);
	else if (read_sysfs_int(hwmon, "fan1_input", &v) == 0)
		s->fan = (int)v;

	/* PSU cap: power1_cap in uW; psu_cap (deprecated) is the firmware enum */
	s->psu_cap_w = -1;
	if (read_sysfs_int(hwmon, "power1_cap", &v) == 0) {
		s->psu_cap_w = (int)(v / 1000000);
	} else if (read_sysfs_int(hwmon, "psu_cap", &v) == 0) {
		static const int capw[] = { 600, 450, 300, 150 };
		s->psu_cap_w = (v >= 0 && v <= 3) ? capw[v] : 0;
	}

	if (read_sysfs_int(hwmon, "energy1_input", &v) == 0) {
		s->energy_uj = v;
		s->have_energy = 1;
	}

	/* Raw fault bitmasks; the intrusion alarms only say "some bit is set" */
	if (read_sysfs_int(hwmon, "fault_status_raw", &v) == 0 ||
	    read_sysfs_int(hwmon, "intrusion0_alarm", &v) == 0) {
		s->fault_status = (unsigned)v;
		s->have_fault_status = 1;
	}
	if (read_sysfs_int(hwmon, "fault_log_raw", &v) == 0 ||
	    read_sysfs_int(hwmon, "intrusion1_alarm", &v) == 0) {
		s->fault_log = (unsigned)v;
		s->have_fault_log = 1;
	}

	for (int i = 0; i < WV_NALARM; i++)
		s->alarm[i] = read_sysfs_int(hwmon, alarm_attrs[i].attr, &v) == 0 ?
			      (v != 0) : -1;

	/* The module answers ENODATA once the daemon's data is stale. */
	s->ok = s->have_in || s->have_curr || s->have_power;
	s->instance = hwmon_instance(hwmon);
	read_sysfs_str(hwmon, "uid", s->uid, sizeof(s->uid));
}

/* Fill the identity of s (UID from its hwmon uid attribute) from the
 * daemon's device list. */
static void info_from_list(struct wv_snap *s, const struct wv_listdev *l, int n)
{
	for (int i = 0; i < n; i++) {
		const char *ed;

		if (strcasecmp(l[i].uid_hex, s->uid) != 0)
			continue;
		snprintf(s->fw, sizeof(s->fw), "%u", l[i].fw);
		snprintf(s->build, sizeof(s->build), "%s", l[i].build);
		snprintf(s->hwrev, sizeof(s->hwrev), "%02X%02X", l[i].vendor, l[i].product);
		ed = edition_name(l[i].vendor, l[i].product);
		if (ed)
			snprintf(s->name, sizeof(s->name), "%s", ed);
		return;
	}
}

/* Every local device's readings, by hwmon instance; returns how many.
 * Identity comes from the daemon's device list, or, from a module or
 * daemon older than 1.9.0 (no uid attribute), GET_DEVICE_INFO. */
static int read_local_all(struct wv_snap *snaps, int max)
{
	char dirs[WV_MAXDEV][PATH_MAX];
	struct wv_listdev l[WV_LIST_MAX];
	int n = find_hwmon_paths(dirs, max < WV_MAXDEV ? max : WV_MAXDEV);
	int nl = -1;

	for (int i = 0; i < n; i++) {
		read_local_at(dirs[i], &snaps[i]);
		if (snaps[i].uid[0]) {
			if (nl == -1) {
				nl = list_devices(l, WV_LIST_MAX, 1);
				if (nl < 0)
					nl = 0;
			}
			info_from_list(&snaps[i], l, nl);
		} else {
			get_local_info(&snaps[i]);
		}
	}
	/* By instance: index 0, the hwmon device "wireview", first. */
	for (int i = 1; i < n; i++)
		for (int j = i; j > 0 && snaps[j].instance < snaps[j - 1].instance; j--) {
			struct wv_snap t = snaps[j];
			snaps[j] = snaps[j - 1];
			snaps[j - 1] = t;
		}
	if (n > 1)
		for (int i = 0; i < n; i++) {
			size_t ul = strlen(snaps[i].uid);
			snprintf(snaps[i].source, sizeof(snaps[i].source), "local %s",
				 ul > 4 ? snaps[i].uid + ul - 4 : snaps[i].uid);
		}
	return n;
}

/* The local device commands address: the --device one if given, else
 * the first by instance. Returns 0, or -1 if there is none. */
static int read_local(struct wv_snap *s)
{
	static struct wv_snap all[WV_MAXDEV];
	int n = read_local_all(all, WV_MAXDEV);
	char sel[25];

	if (n == 0)
		return -1;
	if (g_sel_set) {
		for (int i = 0; i < 12; i++)
			snprintf(sel + i * 2, 3, "%02X", g_sel_uid[i]);
		for (int i = 0; i < n; i++)
			if (strcasecmp(all[i].uid, sel) == 0) {
				*s = all[i];
				snprintf(s->source, sizeof(s->source), "local");
				return 0;
			}
		return -1;
	}
	*s = all[0];
	snprintf(s->source, sizeof(s->source), "local");
	return 0;
}

/* ---------- top: live monitor (local sysfs + remote /sensors) ---------- */

/* UTF-8 glyphs + ANSI (explicit bytes so any compiler is happy) */
#define ESC   "\033"
#define BLK   "\xe2\x96\x88"   /* full block  */
#define SHADE "\xe2\x96\x91"   /* light shade */
#define TL    "\xe2\x95\xad"   /* round corner top-left */
#define BL    "\xe2\x95\xb0"   /* round corner bottom-left */
#define HR    "\xe2\x94\x80"   /* horizontal */
#define VB    "\xe2\x94\x82"   /* vertical */
#define DEG   "\xc2\xb0"       /* degree */

/* ---------- HTTP client (remote daemons: top, --host) ---------- */

#define HTTP_PORT_DEFAULT 9876

/* Split "host", "host:port", "[v6addr]:port" or a bare IPv6 address. */
static int split_hostport(const char *hostport, char *host, size_t hcap,
			  char *port, size_t pcap)
{
	const char *p = hostport, *colon;
	size_t hl;

	snprintf(port, pcap, "%d", HTTP_PORT_DEFAULT);
	if (*p == '[') {
		const char *rb = strchr(p, ']');
		if (!rb)
			return -1;
		hl = (size_t)(rb - p - 1);
		if (rb[1] == ':' && rb[2])
			snprintf(port, pcap, "%s", rb + 2);
		p++;
	} else if ((colon = strchr(p, ':')) != NULL && !strchr(colon + 1, ':')) {
		hl = (size_t)(colon - p);
		if (colon[1])
			snprintf(port, pcap, "%s", colon + 1);
	} else {
		hl = strlen(p);	/* no port, or a bare IPv6 address */
	}
	if (hl == 0 || hl >= hcap)
		return -1;
	memcpy(host, p, hl);
	host[hl] = '\0';
	return 0;
}

static int write_all(int fd, const char *buf, size_t len)
{
	while (len > 0) {
		ssize_t w = write(fd, buf, len);
		if (w <= 0)
			return -1;
		buf += w;
		len -= (size_t)w;
	}
	return 0;
}

/* Connect with a 1.5 s limit, trying every address the name resolves to. */
static int http_connect(const char *host, const char *port)
{
	struct addrinfo hints = {0}, *res = NULL;
	hints.ai_family = AF_UNSPEC;
	hints.ai_socktype = SOCK_STREAM;
	if (getaddrinfo(host, port, &hints, &res) != 0)
		return -1;

	int fd = -1;
	for (struct addrinfo *ai = res; ai && fd < 0; ai = ai->ai_next) {
		fd = socket(ai->ai_family, ai->ai_socktype | SOCK_CLOEXEC, ai->ai_protocol);
		if (fd < 0)
			continue;
		fcntl(fd, F_SETFL, O_NONBLOCK);
		int cr = connect(fd, ai->ai_addr, ai->ai_addrlen);
		if (cr < 0 && errno == EINPROGRESS) {
			struct pollfd pfd = { .fd = fd, .events = POLLOUT };
			if (poll(&pfd, 1, 1500) == 1) {
				int err = 0; socklen_t el = sizeof(err);
				getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &el);
				cr = err ? -1 : 0;
			}
		}
		if (cr != 0) {
			close(fd);
			fd = -1;
			continue;
		}
		fcntl(fd, F_SETFL, 0);
	}
	freeaddrinfo(res);
	return fd;
}

/*
 * One HTTP/1.0 request to a wireviewd listener. body may be NULL (no
 * Content-* headers are sent then); extra_headers is NULL or a block of
 * complete "Name: value\r\n" lines. The response body, headers stripped,
 * lands in out (NUL-terminated, truncated to cap - 1) and the status code in
 * *status. Returns 0 when a response arrived, -1 if the host could not be
 * reached or the reply was not HTTP.
 */
static int http_request(const char *hostport, const char *method, const char *path,
			const char *body, const char *extra_headers, int timeout_ms,
			char *out, size_t cap, int *status)
{
	char host[128], port[16];
	if (cap < 2 || split_hostport(hostport, host, sizeof(host), port, sizeof(port)) < 0)
		return -1;

	char req[4096];
	int n;
	if (body)
		n = snprintf(req, sizeof(req),
			"%s %s HTTP/1.0\r\nHost: %s\r\nConnection: close\r\n%s"
			"Content-Type: application/json\r\nContent-Length: %zu\r\n\r\n%s",
			method, path, host, extra_headers ? extra_headers : "",
			strlen(body), body);
	else
		n = snprintf(req, sizeof(req),
			"%s %s HTTP/1.0\r\nHost: %s\r\nConnection: close\r\n%s\r\n",
			method, path, host, extra_headers ? extra_headers : "");
	if (n < 0 || (size_t)n >= sizeof(req))
		return -1;

	int fd = http_connect(host, port);
	if (fd < 0)
		return -1;

	struct timeval tv = { .tv_sec = timeout_ms / 1000,
			      .tv_usec = (timeout_ms % 1000) * 1000 };
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

	int rc = -1;
	if (write_all(fd, req, (size_t)n) == 0) {
		size_t total = 0;
		ssize_t r;
		while (total < cap - 1 && (r = read(fd, out + total, cap - 1 - total)) > 0)
			total += (size_t)r;
		out[total] = '\0';
		if (sscanf(out, "HTTP/%*s %d", status) == 1)
			rc = 0;
	}
	close(fd);
	if (rc < 0)
		return -1;

	char *b = strstr(out, "\r\n\r\n");
	if (b)
		memmove(out, b + 4, strlen(b + 4) + 1);
	else
		out[0] = '\0';
	return 0;
}

/* GET /sensors for top; any non-200 reply counts as unreachable. */
static int http_get_sensors(const char *hostport, char *out, size_t cap)
{
	int status = 0;
	if (http_request(hostport, "GET", "/sensors", NULL, NULL, 2000,
			 out, cap, &status) < 0 || status != 200)
		return -1;
	return 0;
}

/*
 * ---- a small JSON reader for GET /sensors and GET /config ----
 *
 * Not a validator: it walks the structure far enough to find an object's
 * own members, skipping strings (with their escapes) and nested values, so
 * text inside a string or a key of a nested object never matches. Every
 * step stops at the terminating NUL, so a truncated body reads as absent
 * members, never past the buffer.
 */
static const char *js_ws(const char *p)
{
	while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')
		p++;
	return p;
}

/* p is on a '"'; returns the byte after the closing quote, NULL if the
 * string is unterminated. */
static const char *js_skip_string(const char *p)
{
	for (p++; *p; p++) {
		if (*p == '\\') {
			if (!p[1])
				return NULL;
			p++;
		} else if (*p == '"') {
			return p + 1;
		}
	}
	return NULL;
}

/* Skip one value (string, object, array or scalar) at p; returns the byte
 * after it, NULL if it is missing or truncated. */
static const char *js_skip_value(const char *p)
{
	p = js_ws(p);
	if (*p == '"')
		return js_skip_string(p);
	if (*p == '{' || *p == '[') {
		size_t depth = 0;
		while (*p) {
			if (*p == '"') {
				p = js_skip_string(p);
				if (!p)
					return NULL;
				continue;
			}
			if (*p == '{' || *p == '[') {
				depth++;
			} else if (*p == '}' || *p == ']') {
				if (--depth == 0)
					return p + 1;
			}
			p++;
		}
		return NULL;
	}
	const char *s = p;	/* number, true, false, null */
	while (*p && *p != ',' && *p != '}' && *p != ']' && *p != ' ' &&
	       *p != '\t' && *p != '\n' && *p != '\r' && *p != '"' &&
	       *p != '{' && *p != '[' && *p != ':')
		p++;
	return p == s ? NULL : p;
}

/* The value of member key of the object at obj (only its own members, the
 * first one wins), whitespace skipped; NULL if obj is not an object or has
 * no such member before it ends or breaks off. */
static const char *js_member(const char *obj, const char *key)
{
	size_t klen = strlen(key);
	const char *p = js_ws(obj);

	if (*p != '{')
		return NULL;
	p = js_ws(p + 1);
	while (*p == '"') {
		const char *kend = js_skip_string(p);
		if (!kend)
			return NULL;
		const char *v = js_ws(kend);
		if (*v != ':')
			return NULL;
		v = js_ws(v + 1);
		if ((size_t)(kend - p - 2) == klen && memcmp(p + 1, key, klen) == 0)
			return v;
		p = js_skip_value(v);
		if (!p)
			return NULL;
		p = js_ws(p);
		if (*p != ',')
			return NULL;
		p = js_ws(p + 1);
	}
	return NULL;
}

/* A number at v (NULL-safe); 1 and *out set if there is one. */
static int js_number_at(const char *v, double *out)
{
	char *end;

	if (!v || !(*v == '-' || (*v >= '0' && *v <= '9')))
		return 0;
	*out = strtod(v, &end);
	return end != v;
}

/* Member key of obj as a number; 1 and *out set if present and numeric. */
static int js_num(const char *obj, const char *key, double *out)
{
	return js_number_at(js_member(obj, key), out);
}

/* Member key of obj as a string, unescaped into out (always terminated,
 * truncated to n - 1). \uXXXX other than ASCII becomes '?', as wireviewd
 * writes non-ASCII bytes. Returns 1 if the member is a string. */
static int js_str(const char *obj, const char *key, char *out, size_t n)
{
	const char *p = js_member(obj, key);
	size_t i = 0;

	out[0] = '\0';
	if (!p || *p != '"')
		return 0;
	for (p++; *p && *p != '"'; p++) {
		char c = *p;
		if (c == '\\') {
			p++;
			switch (*p) {
			case 'b': c = '\b'; break;
			case 'f': c = '\f'; break;
			case 'n': c = '\n'; break;
			case 'r': c = '\r'; break;
			case 't': c = '\t'; break;
			case 'u': {
				unsigned u = 0;
				int k;
				for (k = 1; k <= 4 && hex_nibble(p[k]) >= 0; k++)
					u = u << 4 | (unsigned)hex_nibble(p[k]);
				if (k <= 4)
					return 1;	/* broken escape: keep what we have */
				p += 4;
				c = u >= 0x01 && u < 0x80 ? (char)u : '?';
				break;
			}
			case '\0':
				return 1;
			default:	/* \" \\ \/ */
				c = *p;
			}
		}
		if (i + 1 < n) {
			out[i++] = c;
			out[i] = '\0';
		}
	}
	return 1;
}

/* Member key of obj as an array of up to 6 numbers into out; returns the
 * count read (it stops at the first element that is not a number). */
static int js_arr6(const char *obj, const char *key, double out[6])
{
	const char *p = js_member(obj, key);
	int i = 0;

	if (!p || *p != '[')
		return 0;
	p = js_ws(p + 1);
	while (i < 6 && js_number_at(p, &out[i])) {
		i++;
		p = js_skip_value(p);
		if (!p)
			break;
		p = js_ws(p);
		if (*p != ',')
			break;
		p = js_ws(p + 1);
	}
	return i;
}

/* Round a reading to the integer sysfs unit the snapshot stores. */
static long long to_ll(double x)
{
	return (long long)(x >= 0 ? x + 0.5 : x - 0.5);
}

/* One device object of GET /sensors into a snapshot. */
static void parse_device(const char *hostport, const char *obj, struct wv_snap *s)
{
	memset(s, 0, sizeof(*s));
	snprintf(s->source, sizeof(s->source), "%s", hostport);
	js_str(obj, "name", s->name, sizeof(s->name));
	js_str(obj, "hwRev", s->hwrev, sizeof(s->hwrev));
	js_str(obj, "fwVer", s->fw, sizeof(s->fw));
	js_str(obj, "id", s->uid, sizeof(s->uid));
	js_str(obj, "buildString", s->build, sizeof(s->build));

	/*
	 * A reading is marked present only when its key is there with a
	 * number, so "sensors" leaves out what the document lacks instead of
	 * printing it as 0. /sensors never has the average or Vdd voltage.
	 */
	double pv[6] = {0}, pc[6] = {0}, d;
	int nv = js_arr6(obj, "pinVoltage", pv);
	int nc = js_arr6(obj, "pinCurrent", pc);
	for (int i = 0; i < 6; i++) {
		s->in_mv[i] = to_ll(pv[i] * 1000.0);
		s->curr_ma[i] = to_ll(pc[i] * 1000.0);
		s->power_uw[i + 1] = to_ll(pv[i] * pc[i] * 1e6);
		if (i < nv)
			s->have_in |= 1u << i;
		if (i < nc)
			s->have_curr |= 1u << i;
		if (i < nv && i < nc)
			s->have_power |= 1u << (i + 1);
	}
	if (js_num(obj, "sumCurrentA", &d)) {
		s->curr_ma[6] = to_ll(d * 1000.0);
		s->have_curr |= 1u << 6;
	}
	if (js_num(obj, "sumPowerW", &d)) {
		s->power_uw[0] = to_ll(d * 1e6);
		s->have_power |= 1u;
	}

	/* A disconnected sensor reads -100.0 (wireviewd after 1.7.1, the
	 * desktop app); older daemons sent 0.0, so an external at 0.0 is
	 * also "not present". Onboard sensors count as present at 0.0.
	 * -40.0 is the lowest real reading published, so keep it. */
	static const char *const tkeys[4] = { "tempInC", "tempOutC", "ext1C", "ext2C" };
	for (int i = 0; i < 4; i++) {
		if (!js_num(obj, tkeys[i], &d))
			continue;
		if (d < -40.0 || (i >= 2 && d == 0.0))
			continue;
		s->temp_mc[i] = to_ll(d * 1000.0);
		s->have_temp |= 1u << i;
	}

	/* psuCapW 0 is the device saying "unknown"; no key is -1. */
	s->psu_cap_w = js_num(obj, "psuCapW", &d) ? (int)d : -1;
	if (js_num(obj, "faultStatus", &d)) {
		s->fault_status = (unsigned)d;
		s->have_fault_status = 1;
	}
	if (js_num(obj, "faultLog", &d)) {
		s->fault_log = (unsigned)d;
		s->have_fault_log = 1;
	}
	s->fan = js_num(obj, "fan", &d) ? (int)d : -1;
	if (js_num(obj, "energyJ", &d)) {
		s->energy_uj = to_ll(d * 1e6);
		s->have_energy = 1;
	}
	for (int i = 0; i < WV_NALARM; i++)
		s->alarm[i] = -1;	/* /sensors carries no per-channel alarms */
	if (s->name[0] == '\0') snprintf(s->name, sizeof(s->name), WV_DEFAULT_NAME);
	const char *cp = js_member(obj, "connected");
	s->ok = !(cp && strncmp(cp, "false", 5) == 0);
}

/* The complete device objects in the root's "devices" array, up to max; a
 * truncated body stops at the last complete one, other elements are
 * skipped. Returns the number of snapshots written. */
static int parse_remote(const char *hostport, const char *body,
			struct wv_snap *snaps, int max)
{
	const char *p = js_member(body, "devices");
	int n = 0;

	if (!p || *p != '[')
		return 0;
	p = js_ws(p + 1);
	while (n < max && *p && *p != ']') {
		const char *end = js_skip_value(p);
		if (!end)
			break;
		if (*p == '{')
			parse_device(hostport, p, &snaps[n++]);
		p = js_ws(end);
		if (*p != ',')
			break;
		p = js_ws(p + 1);
	}
	return n;
}

/* ---------- remote commands (--host) ---------- */

static void b64_encode(const uint8_t *in, size_t len, char *out)
{
	static const char T[] =
		"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
	size_t i, o = 0;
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

static int b64val(char c)
{
	if (c >= 'A' && c <= 'Z') return c - 'A';
	if (c >= 'a' && c <= 'z') return c - 'a' + 26;
	if (c >= '0' && c <= '9') return c - '0' + 52;
	if (c == '+') return 62;
	if (c == '/') return 63;
	return -1;
}

/* Returns the decoded length, or -1 on a bad character or overflow. */
static int b64_decode(const char *in, uint8_t *out, size_t outcap)
{
	size_t outlen = 0;
	uint32_t acc = 0;
	int bits = 0;
	for (const char *p = in; *p; p++) {
		if (*p == '=')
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

static int random_bytes(uint8_t *buf, size_t n)
{
	if (getrandom(buf, n, 0) == (ssize_t)n)
		return 0;
	int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return -1;
	int rc = read_full(fd, buf, n);
	close(fd);
	return rc;
}

/*
 * The shared secret for signed writes: --secret-file FILE, else
 * $WIREVIEW_SECRET (never a command-line value, which ps would show). The
 * file is read like the daemon reads /etc/wireview/config: the first
 * "secret=" value or bare line wins, '#' lines and other key=value lines are
 * skipped. So a file holding just the passphrase works, and so does the
 * daemon's own config on the same machine. Truncated to the daemon's 127.
 */
static int load_secret(char *out, size_t cap)
{
	out[0] = '\0';
	if (g_secret_file) {
		FILE *f = fopen(g_secret_file, "r");
		if (!f) {
			fprintf(stderr, "wireviewctl: %s: %s\n", g_secret_file, strerror(errno));
			return -1;
		}
		char line[192];
		while (!out[0] && fgets(line, sizeof(line), f)) {
			size_t n = strlen(line);
			while (n && (line[n - 1] == '\n' || line[n - 1] == '\r' ||
				     line[n - 1] == ' ' || line[n - 1] == '\t'))
				line[--n] = '\0';
			char *p = line;
			while (*p == ' ' || *p == '\t') p++;
			if (*p == '#' || *p == '\0')
				continue;
			char *eq = strchr(p, '=');
			if (eq) {
				*eq = '\0';
				char *val = eq + 1;
				while (*val == ' ' || *val == '\t') val++;
				if (strcmp(p, "secret") == 0)
					snprintf(out, cap, "%s", val);
			} else {
				snprintf(out, cap, "%s", p);
			}
		}
		explicit_bzero(line, sizeof(line));
		fclose(f);
		if (!out[0]) {
			fprintf(stderr, "wireviewctl: no secret found in %s\n", g_secret_file);
			return -1;
		}
		return 0;
	}

	const char *env = getenv("WIREVIEW_SECRET");
	if (env && env[0]) {
		snprintf(out, cap, "%s", env);
		return 0;
	}
	fprintf(stderr, "wireviewctl: remote writes are signed: pass --secret-file FILE "
		"or set WIREVIEW_SECRET\n");
	return -1;
}

static void remote_unreachable(void)
{
	fprintf(stderr, "wireviewctl: cannot reach wireviewd at %s\n"
		"(is remote_enabled=1 set in its /etc/wireview/config?)\n", g_host);
}

/* Non-2xx reply: show the status and the daemon's {"error":...} body. */
static void remote_fail(int status, char *body)
{
	size_t n = strlen(body);
	while (n && (body[n - 1] == '\n' || body[n - 1] == '\r'))
		body[--n] = '\0';
	fprintf(stderr, "wireviewctl: %s: HTTP %d%s%s\n", g_host, status,
		body[0] ? ": " : "", body);
}

/*
 * POST /command with the daemon's auth headers: X-Auth-Ts (unix time),
 * X-Auth-Nonce (16 random bytes, hex) and X-Auth-Sig, the lowercase hex
 * HMAC-SHA256 of "ts\nnonce\nbody" under the shared secret. Returns 0 on a
 * 2xx reply, 1 otherwise (after printing why).
 */
static int http_command(const char *json_in)
{
	char secret[128];
	/* --device: the daemon picks the device by deviceId (the UID). */
	char *with_id = NULL;
	const char *json = json_in;
	if (g_remote_uid[0] && json_in[0] == '{') {
		size_t cap = strlen(json_in) + 64;
		with_id = malloc(cap);
		if (!with_id)
			return 1;
		snprintf(with_id, cap, "{\"deviceId\":\"%s\"%s%s", g_remote_uid,
			 json_in[1] == '}' ? "" : ",", json_in + 1);
		json = with_id;
	}
	if (load_secret(secret, sizeof(secret)) < 0) {
		free(with_id);
		return 1;
	}

	char ts[24], nonce[33], sig[65];
	uint8_t rnd[16], mac[32];
	snprintf(ts, sizeof(ts), "%lld", (long long)time(NULL));
	if (random_bytes(rnd, sizeof(rnd)) < 0) {
		fprintf(stderr, "wireviewctl: no random source for the nonce\n");
		explicit_bzero(secret, sizeof(secret));
		free(with_id);
		return 1;
	}
	hex_encode(rnd, sizeof(rnd), nonce);

	size_t mcap = strlen(ts) + strlen(nonce) + strlen(json) + 3;
	char *msg = malloc(mcap);
	if (!msg) {
		explicit_bzero(secret, sizeof(secret));
		free(with_id);
		return 1;
	}
	int mlen = snprintf(msg, mcap, "%s\n%s\n%s", ts, nonce, json);
	hmac_sha256((const uint8_t *)secret, strlen(secret),
		    (const uint8_t *)msg, (size_t)mlen, mac);
	hex_encode(mac, sizeof(mac), sig);
	explicit_bzero(secret, sizeof(secret));
	free(msg);

	char hdrs[256];
	snprintf(hdrs, sizeof(hdrs),
		 "X-Auth-Ts: %s\r\nX-Auth-Nonce: %s\r\nX-Auth-Sig: %s\r\n", ts, nonce, sig);

	char resp[4096];
	int status = 0;
	int hr = http_request(g_host, "POST", "/command", json, hdrs, 5000,
			      resp, sizeof(resp), &status);
	free(with_id);
	if (hr < 0) {
		remote_unreachable();
		return 1;
	}
	if (status < 200 || status > 299) {
		remote_fail(status, resp);
		return 1;
	}
	return 0;
}

/* The device of a GET /sensors body that --host commands address: the
 * one --device chose, else the first (the daemon's primary). Returns 1
 * with *s filled, 0 if there is none. */
static int remote_pick(const char *body, struct wv_snap *s)
{
	static struct wv_snap all[WV_MAXDEV];
	int n = parse_remote(g_host, body, all, WV_MAXDEV);

	for (int i = 0; i < n; i++)
		if (!g_remote_uid[0] || strcasecmp(all[i].uid, g_remote_uid) == 0) {
			*s = all[i];
			return 1;
		}
	return 0;
}

/* GET /sensors from --host into body; 0 on a 200 reply. */
static int remote_get_sensors(char *body, size_t cap)
{
	int status = 0;
	if (http_request(g_host, "GET", "/sensors", NULL, NULL, 3000,
			 body, cap, &status) < 0) {
		remote_unreachable();
		return -1;
	}
	if (status != 200) {
		remote_fail(status, body);
		return -1;
	}
	return 0;
}

/* info / build over HTTP: the /sensors fields fwVer, id and buildString.
 * The config version is not published there, so info omits it. */
static int remote_info(int build_only)
{
	static char body[65536];
	struct wv_snap s;
	if (remote_get_sensors(body, sizeof(body)) < 0)
		return 1;
	if (remote_pick(body, &s) < 1) {
		fprintf(stderr, "wireviewctl: %s: device not connected\n", g_host);
		return 1;
	}
	if (build_only) {
		printf("build: %s\n", s.build[0] ? s.build : "(empty)");
		return 0;
	}
	/* A field the document lacks gets no line rather than an empty one. */
	if (s.fw[0])
		printf("firmware: %s\n", s.fw);
	if (s.uid[0]) {
		printf("uid: ");
		for (const char *p = s.uid; *p; p++)	/* lowercase, as the local path prints */
			putchar(*p >= 'A' && *p <= 'F' ? *p - 'A' + 'a' : *p);
		printf("\n");
	}
	if (s.build[0])
		printf("build: %s\n", s.build);
	/* hwRev is "EF06" from a daemon that knows the editions, "" from an
	 * older one, whose device is a Pro II (it accepts no other). */
	if (s.hwrev[0])
		printf("product: %s\n", s.hwrev);
	else
		printf("product: %02X%02X (assumed: this wireviewd does not report it)\n",
		       WV_VENDOR_TG, WV_PRODUCT_PRO2);
	printf("edition: %s\n", s.name);
	return 0;
}

/* read-config over HTTP: GET /config -> {"deviceId","version","data":b64}. */
static int remote_read_config(void)
{
	char body[2048], path[64];
	int status = 0;
	if (g_remote_uid[0])
		snprintf(path, sizeof(path), "/config?id=%s", g_remote_uid);
	else
		snprintf(path, sizeof(path), "/config");
	if (http_request(g_host, "GET", path, NULL, NULL, 5000,
			 body, sizeof(body), &status) < 0) {
		remote_unreachable();
		return 1;
	}
	if (status != 200) {
		remote_fail(status, body);
		return 1;
	}

	char b64[1024];
	uint8_t cfg[512];
	double ver;
	js_str(body, "data", b64, sizeof(b64));
	int n = b64_decode(b64, cfg, sizeof(cfg));
	if (n <= 0 || !js_num(body, "version", &ver)) {
		fprintf(stderr, "wireviewctl: %s: malformed /config reply\n", g_host);
		return 1;
	}
	fprintf(stderr, "config_version: %d, size: %d bytes\n", (int)ver, n);
	for (int i = 0; i < n; i++)
		printf("%02x", cfg[i]);
	printf("\n");
	return 0;
}

/* ---------- --device and the device list ---------- */

static int resolve_device(void)
{
	if (g_host) {
		static char body[65536];
		static struct wv_snap all[WV_MAXDEV];
		struct wv_listdev l[WV_MAXDEV];
		int n, m;

		if (remote_get_sensors(body, sizeof(body)) < 0)
			return 1;
		n = parse_remote(g_host, body, all, WV_MAXDEV);
		memset(l, 0, sizeof(l));
		for (int i = 0; i < n; i++) {
			snprintf(l[i].uid_hex, sizeof(l[i].uid_hex), "%s", all[i].uid);
			l[i].index = i;
		}
		m = match_device(g_device, l, n);
		if (m < 0) {
			fprintf(stderr, "wireviewctl: %s: %s device '%s'; devices there:\n",
				g_host, m == -2 ? "more than one" : "no", g_device);
			for (int i = 0; i < n; i++)
				fprintf(stderr, "  %d  %s  %s\n", i, all[i].uid, all[i].name);
			return 1;
		}
		snprintf(g_remote_uid, sizeof(g_remote_uid), "%s", l[m].uid_hex);
		return 0;
	}

	struct wv_listdev l[WV_LIST_MAX];
	int n = list_devices(l, WV_LIST_MAX, 0);
	if (n == SOCK_OLD) {
		fprintf(stderr, "wireviewctl: this wireviewd drives a single device; "
			"--device needs wireviewd 1.9.0 or newer\n");
		return 1;
	}
	if (n < 0)
		return 1;
	int m = match_device(g_device, l, n);
	if (m < 0) {
		fprintf(stderr, "wireviewctl: %s device '%s'. Devices:\n",
			m == -2 ? "more than one" : "no", g_device);
		print_device_list(stderr, l, n);
		return 1;
	}
	memcpy(g_sel_uid, l[m].uid, 12);
	g_sel_set = 1;
	return 0;
}

static int require_target(const char *op)
{
	if (g_sel_set || g_remote_uid[0])
		return 0;
	if (g_host) {
		static char body[65536];
		static struct wv_snap all[WV_MAXDEV];
		int n;

		if (remote_get_sensors(body, sizeof(body)) < 0)
			return 0;	/* the command reports the failure */
		n = parse_remote(g_host, body, all, WV_MAXDEV);
		if (n <= 1)
			return 0;
		fprintf(stderr, "wireviewctl: %s: %d devices on %s; choose one with "
			"--device:\n", op, n, g_host);
		for (int i = 0; i < n; i++)
			fprintf(stderr, "  %d  %s  %s\n", i, all[i].uid, all[i].name);
		return 1;
	}

	struct wv_listdev l[WV_LIST_MAX];
	int n = list_devices(l, WV_LIST_MAX, 1), up = 0;
	for (int i = 0; i < n; i++)
		up += l[i].state != 2;
	if (up <= 1)
		return 0;
	fprintf(stderr, "wireviewctl: %s: %d devices are connected; choose one with "
		"--device (index, UID or USB serial, or their last digits):\n", op, up);
	print_device_list(stderr, l, n);
	return 1;
}

static int ser_cmd_devices(void);

static int cmd_devices(void)
{
	if (g_serial)
		return ser_cmd_devices();
	if (g_host) {
		static char body[65536];
		static struct wv_snap all[WV_MAXDEV];
		int n;

		if (remote_get_sensors(body, sizeof(body)) < 0)
			return 1;
		n = parse_remote(g_host, body, all, WV_MAXDEV);
		printf("%-3s %-24s %-30s %s\n", "IDX", "UID", "EDITION", "FW");
		for (int i = 0; i < n; i++)
			printf("%-3d %-24s %-30s %s\n", i, all[i].uid, all[i].name,
			       all[i].fw[0] ? all[i].fw : "-");
		return 0;
	}

	struct wv_listdev l[WV_LIST_MAX];
	int n = list_devices(l, WV_LIST_MAX, 0);
	if (n == SOCK_OLD) {
		/* One device at most: show what GET_DEVICE_INFO knows. */
		struct wv_devinfo di;
		if (local_device_info(&di, 3) != 0) {
			fprintf(stderr, "wireviewctl: no device connected\n");
			return 1;
		}
		memset(l, 0, sizeof(l[0]));
		memcpy(l[0].uid, di.uid, 12);
		for (int k = 0; k < 12; k++)
			snprintf(l[0].uid_hex + k * 2, 3, "%02X", di.uid[k]);
		l[0].vendor = di.vendor;
		l[0].product = di.product;
		l[0].fw = di.fw;
		l[0].flags = 1;
		n = 1;
	}
	if (n < 0)
		return 1;
	if (n == 0) {
		printf("no device has connected since wireviewd started\n");
		return 0;
	}
	print_device_list(stdout, l, n);
	return 0;
}

/* ---------- Direct serial (--serial): no daemon, no module ---------- */

/*
 * --serial reads the device over its USB serial port, as wireviewd and the
 * WireView app do, for systems that run neither the module nor the daemon
 * (an immutable distribution, say). It only reads: devices, info, build
 * and sensors. The port must be free, since wireviewd and the app take it
 * for themselves (TIOCEXCL), and so does wireviewctl while it runs.
 */

/* Overridable (-D) so the e2e test can serve fake ports from a fake tree. */
#ifndef SYS_CLASS_TTY
#define SYS_CLASS_TTY "/sys/class/tty"
#endif
#ifndef DEV_DIR
#define DEV_DIR "/dev"
#endif
#define WIREVIEW_USB_VID "0483"
#define WIREVIEW_USB_PID "5740"

/* Firmware command bytes (as in wireviewd). */
#define CMD_READ_VENDOR_DATA   0x01
#define CMD_READ_UID           0x02
#define CMD_READ_SENSOR_VALUES 0x04
#define CMD_READ_CONFIG        0x05
#define CMD_READ_BUILD_INFO    0x0D

/* The firmware's SensorStruct (Pack=4, little-endian), as in wireviewd. */
struct __attribute__((packed)) wv_frame_pin {
	int16_t  voltage;	/* mV */
	uint16_t _pad;
	uint32_t current;	/* mA */
	uint32_t power;		/* mW */
};

struct __attribute__((packed)) wv_frame {
	int16_t  ts[4];		/* 0.1 degC */
	uint16_t vdd;		/* mV */
	uint8_t  fan_duty;	/* % */
	uint8_t  _pad1;
	struct wv_frame_pin pins[6];
	uint32_t total_power;	/* mW */
	uint32_t total_current;	/* mA */
	uint16_t avg_voltage;	/* mV */
	uint8_t  hpwr_cap;
	uint8_t  _pad2;
	uint16_t fault_status;
	uint16_t fault_log;
};

_Static_assert(sizeof(struct wv_frame) == 100, "SensorStruct size mismatch");

/* The WireView II family's SensorStruct: a fan tachometer after the duty
 * moves the pins 4 bytes on. ts[2] and ts[3] are reserved. */
struct __attribute__((packed)) wv_frame_wv2 {
	int16_t  ts[4];
	uint16_t vdd;
	uint8_t  fan_duty;
	uint8_t  _pad1;
	uint16_t fan_tach;
	uint16_t _pad_tach;
	struct wv_frame_pin pins[6];
	uint32_t total_power;
	uint32_t total_current;
	uint16_t avg_voltage;
	uint8_t  hpwr_cap;
	uint8_t  _pad2;
	uint16_t fault_status;
	uint16_t fault_log;
};

_Static_assert(sizeof(struct wv_frame_wv2) == 104, "WireView II SensorStruct size");

/* A WireView II frame in the Pro II layout, as wireviewd converts it: the
 * reserved temperatures out of range (absent), the tachometer dropped. */
static void frame_from_wv2(const struct wv_frame_wv2 *w, struct wv_frame *f)
{
	memset(f, 0, sizeof(*f));
	f->ts[0] = w->ts[0];
	f->ts[1] = w->ts[1];
	f->ts[2] = f->ts[3] = INT16_MAX;
	f->vdd = w->vdd;
	f->fan_duty = w->fan_duty;
	memcpy(f->pins, w->pins, sizeof(f->pins));
	f->total_power = w->total_power;
	f->total_current = w->total_current;
	f->avg_voltage = w->avg_voltage;
	f->hpwr_cap = w->hpwr_cap;
	f->fault_status = w->fault_status;
	f->fault_log = w->fault_log;
}

/* One serial port --serial uses. */
struct wv_port {
	char     tty[PATH_MAX];
	char     usb_serial[32];	/* "" if unknown */
	char     usb_path[32];	/* USB port, "3-4"; "" if unknown */
	int      index;		/* position in ttyACM order */
	int      fd;		/* -1 while closed */
	struct termios saved;	/* the port's settings before ser_open() */
	uint8_t  vendor, product, fw, cfg_ver;
	uint8_t  uid[12];
	char     uid_hex[25];
	char     build[33];
	/* Fault debounce, as wireviewd: a bit counts once two frames in a
	 * row carry it. */
	int      have_prev;
	uint16_t prev_status, prev_log;
};

#define WV_MAXPORT 8

static struct wv_port g_ports[WV_MAXPORT];
static int g_nports;

#define SER_UNSUPPORTED (-2)	/* a Thermal Grizzly product this tool does not know */

/* The USB device behind SYS_CLASS_TTY/name: walk up its sysfs path to
 * the first directory with idVendor, whose name is the USB port path
 * ("3-4"). 0, or -1 if the tty is not on USB. */
static int ser_usb_ident(const char *name, char vid[16], char pid[16],
			 struct wv_port *port)
{
	char link[PATH_MAX], p[PATH_MAX];

	snprintf(link, sizeof(link), "%s/%s", SYS_CLASS_TTY, name);
	if (!realpath(link, p))
		return -1;
	while (*p && strcmp(p, "/") != 0) {
		if (read_sysfs_str(p, "idVendor", vid, 16) == 0) {
			if (read_sysfs_str(p, "idProduct", pid, 16) < 0)
				return -1;
			const char *base = strrchr(p, '/');

			read_sysfs_str(p, "serial", port->usb_serial,
				       sizeof(port->usb_serial));
			snprintf(port->usb_path, sizeof(port->usb_path), "%s",
				 base ? base + 1 : p);
			return 0;
		}
		char *slash = strrchr(p, '/');
		if (!slash || slash == p)
			break;
		*slash = '\0';
	}
	return -1;
}

/* Every WireView serial port (USB WIREVIEW_USB_VID:PID ttyACM), by ttyACM
 * number. Returns how many, at most max. */
static int ser_scan(struct wv_port *out, int max)
{
	DIR *d = opendir(SYS_CLASS_TTY);
	struct dirent *ent;
	long order[WV_MAXPORT];
	int n = 0;

	if (!d)
		return 0;
	if (max > WV_MAXPORT)
		max = WV_MAXPORT;
	while ((ent = readdir(d)) != NULL && n < max) {
		char vid[16], pid[16];
		struct wv_port *p = &out[n];

		if (strncmp(ent->d_name, "ttyACM", 6) != 0)
			continue;
		memset(p, 0, sizeof(*p));
		if (ser_usb_ident(ent->d_name, vid, pid, p) < 0 ||
		    strcasecmp(vid, WIREVIEW_USB_VID) != 0 ||
		    strcasecmp(pid, WIREVIEW_USB_PID) != 0)
			continue;
		snprintf(p->tty, sizeof(p->tty), "%s/%s", DEV_DIR, ent->d_name);
		p->fd = -1;
		order[n++] = strtol(ent->d_name + 6, NULL, 10);
	}
	closedir(d);
	for (int i = 1; i < n; i++)
		for (int j = i; j > 0 && order[j] < order[j - 1]; j--) {
			struct wv_port t = out[j];
			long o = order[j];

			out[j] = out[j - 1];
			order[j] = order[j - 1];
			out[j - 1] = t;
			order[j - 1] = o;
		}
	for (int i = 0; i < n; i++)
		out[i].index = i;
	return n;
}

/* Close p, giving the tty back its settings: they belong to the tty, not
 * to this fd, and a wireviewd that handed the port over (as for the
 * WireView app) reads it with its own. */
static void ser_close(struct wv_port *p)
{
	if (p->fd < 0)
		return;
	tcsetattr(p->fd, TCSANOW, &p->saved);
	ioctl(p->fd, TIOCNXCL);
	close(p->fd);
	p->fd = -1;
}

/* Open p->tty raw at 115200 8N1, non-blocking, for this process alone
 * (TIOCEXCL). VMIN=1 makes a read with nothing to read fail with EAGAIN;
 * with VMIN=0 it would return 0, which looks like a hangup. 0, or -1
 * with errno set. */
static int ser_open(struct wv_port *p)
{
	struct termios tio;
	int fd = open(p->tty, O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);

	if (fd < 0)
		return -1;
	/* Root opens a port another process holds exclusively (wireviewd,
	 * the app) despite TIOCEXCL; leave it alone as everyone else must. */
	int excl = 0;
	if (ioctl(fd, TIOCGEXCL, &excl) == 0 && excl) {
		close(fd);
		errno = EBUSY;
		return -1;
	}
	if (tcgetattr(fd, &tio) < 0) {
		int e = errno;
		close(fd);
		errno = e;
		return -1;
	}
	p->saved = tio;
	cfmakeraw(&tio);
	cfsetispeed(&tio, B115200);
	cfsetospeed(&tio, B115200);
	tio.c_cflag = (tio.c_cflag & ~(CSIZE | PARENB | CSTOPB)) | CS8 | CLOCAL | CREAD;
	tio.c_cc[VMIN] = 1;
	tio.c_cc[VTIME] = 0;
	if (tcsetattr(fd, TCSANOW, &tio) < 0) {
		int e = errno;
		close(fd);
		errno = e;
		return -1;
	}
	ioctl(fd, TIOCEXCL);
	tcflush(fd, TCIOFLUSH);
	p->fd = fd;
	p->have_prev = 0;
	return 0;
}

static long ms_since(const struct timespec *t0)
{
	struct timespec now;

	clock_gettime(CLOCK_MONOTONIC, &now);
	return (now.tv_sec - t0->tv_sec) * 1000 + (now.tv_nsec - t0->tv_nsec) / 1000000;
}

/* Read exactly n bytes within timeout_ms. 0, or -1 (timeout, EOF, error). */
static int ser_read(int fd, void *buf, size_t n, int timeout_ms)
{
	struct timespec t0;
	size_t off = 0;

	clock_gettime(CLOCK_MONOTONIC, &t0);
	while (off < n) {
		ssize_t r = read(fd, (uint8_t *)buf + off, n - off);

		if (r > 0) {
			off += (size_t)r;
			continue;
		}
		if (r == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR))
			return -1;
		long left = timeout_ms - ms_since(&t0);
		if (left <= 0)
			return -1;
		struct pollfd pfd = { .fd = fd, .events = POLLIN };
		if (poll(&pfd, 1, (int)left) == 0)
			return -1;
	}
	return 0;
}

/* One command byte out, n reply bytes in. The protocol has no framing, so
 * whatever is still in the line (the welcome text the device sends when
 * the port opens, the tail of an earlier reply) is dropped first. */
static int ser_cmd(struct wv_port *p, uint8_t cmd, void *buf, size_t n)
{
	tcflush(p->fd, TCIFLUSH);
	if (write(p->fd, &cmd, 1) != 1)
		return -1;
	return ser_read(p->fd, buf, n, 1000);
}

static int ser_identify_once(struct wv_port *p)
{
	uint8_t b[96];

	if (ser_cmd(p, CMD_READ_VENDOR_DATA, b, 3) < 0)
		return -1;
	p->vendor = b[0];
	p->product = b[1];
	p->fw = b[2];
	if (!edition_name(b[0], b[1]))
		return b[0] == WV_VENDOR_TG ? SER_UNSUPPORTED : -1;
	if (ser_cmd(p, CMD_READ_UID, p->uid, 12) < 0)
		return -1;
	for (int i = 0; i < 12; i++)
		snprintf(p->uid_hex + i * 2, 3, "%02X", p->uid[i]);

	/* BuildStruct: VendorData(3) + ProductName(32) + BuildInfo(32) + len(1) */
	p->build[0] = '\0';
	if (ser_cmd(p, CMD_READ_BUILD_INFO, b, 68) == 0) {
		memcpy(p->build, b + 35, 32);
		p->build[32] = '\0';
	}

	/* The config version is byte 2 of the config, whose size it sets.
	 * Read all of it, so no tail of it can land in the next reply. */
	p->cfg_ver = 0;
	if (ser_cmd(p, CMD_READ_CONFIG, b, 4) == 0) {
		size_t size = is_wv2(p->vendor, p->product) ? WV2_CONFIG_SIZE :
			      b[2] == 0 ? 72 : b[2] == 1 ? 74 : 96;

		p->cfg_ver = b[2];
		ser_read(p->fd, b + 4, size - 4, 1000);
	}
	return 0;
}

/* Ask p what it is. 0 for a supported device, SER_UNSUPPORTED for another
 * Thermal Grizzly product, -1 if it did not answer as a WireView. */
static int ser_identify(struct wv_port *p)
{
	int rc = ser_identify_once(p);

	if (rc == -1) {
		/* A port just opened can still deliver its welcome text,
		 * or a previous owner's traffic: once more on a quiet line. */
		usleep(300000);
		rc = ser_identify_once(p);
	}
	return rc;
}

/* The same plausibility check as wireviewd's frame_is_sane(). */
static int ser_frame_sane(const struct wv_frame *f)
{
	if (f->fan_duty > 100 || f->_pad1 || f->_pad2 || f->vdd > 6000)
		return 0;
	for (int i = 0; i < 6; i++)
		if (f->pins[i].voltage < -1000 || f->pins[i].voltage > 20000 ||
		    f->pins[i].current > 60000u)
			return 0;
	return 1;
}

/* A sane sensor frame from p, trying up to three times. 0 or -1. */
static int ser_frame(struct wv_port *p, struct wv_frame *f)
{
	for (int tries = 0; tries < 3; tries++) {
		if (is_wv2(p->vendor, p->product)) {
			struct wv_frame_wv2 w;

			if (ser_cmd(p, CMD_READ_SENSOR_VALUES, &w, sizeof(w)) < 0)
				return -1;
			frame_from_wv2(&w, f);
		} else if (ser_cmd(p, CMD_READ_SENSOR_VALUES, f, sizeof(*f)) < 0) {
			return -1;
		}
		if (ser_frame_sane(f))
			return 0;
	}
	return -1;
}

/* fault_status bits behind each of alarm_attrs[], as in wireview_hwmon. */
static const uint16_t alarm_masks[WV_NALARM] = {
	0x01, 0x01, 0x02, 0x02,				/* temps: chip, sensor */
	0x28, 0x28, 0x28, 0x28, 0x28, 0x28,		/* pins: wire OCP, imbalance */
	0x24,						/* total: OCP, imbalance */
	0x10,						/* power: OPP */
};

/* A frame as wireview_hwmon would publish it, in sysfs units. */
static void snap_from_frame(const struct wv_port *p, const struct wv_frame *f,
			    uint16_t status, uint16_t log, struct wv_snap *s)
{
	static const int capw[] = { 600, 450, 300, 150 };
	const char *ed = edition_name(p->vendor, p->product);

	memset(s, 0, sizeof(*s));
	snprintf(s->source, sizeof(s->source), "serial");
	s->instance = p->index;
	snprintf(s->name, sizeof(s->name), "%s", ed ? ed : WV_DEFAULT_NAME);
	snprintf(s->hwrev, sizeof(s->hwrev), "%02X%02X", p->vendor, p->product);
	snprintf(s->fw, sizeof(s->fw), "%u", p->fw);
	snprintf(s->uid, sizeof(s->uid), "%s", p->uid_hex);
	snprintf(s->build, sizeof(s->build), "%s", p->build);
	s->ok = 1;

	for (int i = 0; i < 6; i++) {
		long long mv = f->pins[i].voltage, ma = f->pins[i].current;

		s->in_mv[i] = mv;
		s->curr_ma[i] = ma;
		s->power_uw[i + 1] = mv * ma;
		s->power_uw[0] += mv * ma;
	}
	s->in_mv[6] = f->avg_voltage;
	s->in_mv[7] = f->vdd;
	s->curr_ma[6] = f->total_current;
	s->have_in = 0xFF;
	s->have_curr = 0x7F;
	s->have_power = 0x7F;
	for (int i = 0; i < 4; i++) {
		/* Disconnected sensors report out-of-range values. */
		if (f->ts[i] >= -400 && f->ts[i] <= 2000) {
			s->temp_mc[i] = f->ts[i] * 100LL;
			s->have_temp |= 1u << i;
		}
	}
	/* The Phanteks Edition has no fan: no duty, as pwm1 reports none. */
	s->fan = p->product == WV_PRODUCT_WV2_PH ? -1 : f->fan_duty;
	s->psu_cap_w = f->hpwr_cap < 4 ? capw[f->hpwr_cap] : -1;
	s->fault_status = status;
	s->fault_log = log;
	s->have_fault_status = s->have_fault_log = 1;
	for (int i = 0; i < WV_NALARM; i++)
		s->alarm[i] = (status & alarm_masks[i]) != 0;
}

/* One reading of p into s. Fault bits are debounced across frames as
 * wireviewd does, so the first reading of an open port takes two. */
static int ser_sample(struct wv_port *p, struct wv_snap *s)
{
	struct wv_frame f;
	uint16_t status, log;

	if (!p->have_prev) {
		if (ser_frame(p, &f) < 0)
			return -1;
		p->prev_status = f.fault_status;
		p->prev_log = f.fault_log;
		p->have_prev = 1;
	}
	if (ser_frame(p, &f) < 0)
		return -1;
	status = f.fault_status & p->prev_status;
	log = f.fault_log & p->prev_log;
	p->prev_status = f.fault_status;
	p->prev_log = f.fault_log;
	snap_from_frame(p, &f, status, log, s);
	return 0;
}

/* Why p could not be opened, on stderr. */
static void ser_open_error(const struct wv_port *p, int err)
{
	struct stat st;

	if (err == EBUSY) {
		fprintf(stderr, "wireviewctl: %s is in use (wireviewd or the WireView app "
			"has it open).\nClose the app; where wireviewd runs, leave out "
			"--serial.\n", p->tty);
	} else if (err == EACCES || err == EPERM) {
		struct group *g = stat(p->tty, &st) == 0 ? getgrgid(st.st_gid) : NULL;

		fprintf(stderr, "wireviewctl: %s: permission denied.\n", p->tty);
		if (g)
			fprintf(stderr, "Join its group (sudo usermod -aG %s $USER) and log "
				"in again.\n", g->gr_name);
	} else if (err == ENOTTY || err == EINVAL) {
		fprintf(stderr, "wireviewctl: %s is not a serial port\n", p->tty);
	} else {
		fprintf(stderr, "wireviewctl: %s: %s\n", p->tty, strerror(err));
	}
}

static void ser_close_all(void)
{
	for (int i = 0; i < g_nports; i++)
		ser_close(&g_ports[i]);
	g_nports = 0;
}

/* The device list "devices" prints, from the open ports. */
static int ser_list(struct wv_listdev *l, int max)
{
	int n = g_nports < max ? g_nports : max;

	memset(l, 0, sizeof(*l) * (size_t)n);
	for (int i = 0; i < n; i++) {
		const struct wv_port *p = &g_ports[i];

		memcpy(l[i].uid, p->uid, 12);
		snprintf(l[i].uid_hex, sizeof(l[i].uid_hex), "%s", p->uid_hex);
		l[i].index = p->index;
		l[i].vendor = p->vendor;
		l[i].product = p->product;
		l[i].fw = p->fw;
		l[i].cfg_ver = p->cfg_ver;
		l[i].flags = i == 0;
		snprintf(l[i].usb_serial, sizeof(l[i].usb_serial), "%s", p->usb_serial);
		snprintf(l[i].tty, sizeof(l[i].tty), "%s", p->tty);
		snprintf(l[i].usb_path, sizeof(l[i].usb_path), "%s", p->usb_path);
		snprintf(l[i].build, sizeof(l[i].build), "%s", p->build);
	}
	return n;
}

/*
 * Open and identify the ports --serial addresses: the --serial=PORT one,
 * or every WireView on USB; with --device, only the one it names. Fills
 * g_ports and returns how many, or -1 after printing why there is none
 * (quiet: print nothing).
 */
static int ser_setup(int quiet)
{
	struct wv_port found[WV_MAXPORT];
	int n, ok = 0;

	ser_close_all();
	if (g_serial_port) {
		char real[PATH_MAX], vid[16], pid[16];

		memset(&found[0], 0, sizeof(found[0]));
		snprintf(found[0].tty, sizeof(found[0].tty), "%s", g_serial_port);
		found[0].fd = -1;
		if (realpath(g_serial_port, real)) {
			const char *base = strrchr(real, '/');

			base = base ? base + 1 : real;
			if (strncmp(base, "ttyACM", 6) == 0)
				ser_usb_ident(base, vid, pid, &found[0]);
		}
		n = 1;
	} else {
		n = ser_scan(found, WV_MAXPORT);
		if (n == 0) {
			if (!quiet)
				fprintf(stderr, "wireviewctl: no WireView found on USB "
					"(no %s:%s serial port)\n",
					WIREVIEW_USB_VID, WIREVIEW_USB_PID);
			return -1;
		}
	}

	for (int i = 0; i < n; i++) {
		struct wv_port *p = &found[i];
		int rc;

		if (ser_open(p) < 0) {
			if (!quiet)
				ser_open_error(p, errno);
			continue;
		}
		rc = ser_identify(p);
		if (rc < 0) {
			if (!quiet && rc == SER_UNSUPPORTED)
				fprintf(stderr, "wireviewctl: %s: a Thermal Grizzly product "
					"(%02X%02X) that wireviewctl does not support\n",
					p->tty, p->vendor, p->product);
			else if (!quiet)
				fprintf(stderr, "wireviewctl: %s did not answer as a "
					"WireView\n", p->tty);
			ser_close(p);
			continue;
		}
		g_ports[ok++] = *p;
	}
	g_nports = ok;
	if (ok == 0)
		return -1;

	if (g_device) {
		struct wv_listdev l[WV_MAXPORT];
		int m = match_device(g_device, l, ser_list(l, WV_MAXPORT));

		if (m < 0) {
			if (!quiet) {
				fprintf(stderr, "wireviewctl: %s device '%s'. Devices:\n",
					m == -2 ? "more than one" : "no", g_device);
				print_device_list(stderr, l, g_nports);
			}
			ser_close_all();
			return -1;
		}
		for (int i = 0; i < g_nports; i++)
			if (i != m)
				ser_close(&g_ports[i]);
		g_ports[0] = g_ports[m];
		g_nports = 1;
	}
	return g_nports;
}

static int ser_cmd_devices(void)
{
	struct wv_listdev l[WV_MAXPORT];

	if (ser_setup(0) < 0)
		return 1;
	print_device_list(stdout, l, ser_list(l, WV_MAXPORT));
	ser_close_all();
	return 0;
}

/* info and build over --serial, every device or the --device one. */
static int ser_cmd_info(int build_only)
{
	if (ser_setup(0) < 0)
		return 1;
	for (int i = 0; i < g_nports; i++) {
		const struct wv_port *p = &g_ports[i];
		struct wv_devinfo di;

		if (g_nports > 1) {
			const char *ed = edition_name(p->vendor, p->product);

			printf("%sdevice: %d %s %s\n", i ? "\n" : "", p->index,
			       p->uid_hex, ed ? ed : "unknown");
		}
		if (build_only) {
			printf("build: %s\n", p->build[0] ? p->build : "(empty)");
			continue;
		}
		memset(&di, 0, sizeof(di));
		di.fw = p->fw;
		di.cfg_ver = p->cfg_ver;
		memcpy(di.uid, p->uid, 12);
		snprintf(di.build, sizeof(di.build), "%s", p->build);
		di.vendor = p->vendor;
		di.product = p->product;
		di.product_reported = 1;
		print_devinfo(&di, 1);
		printf("port: %s\n", p->tty);
	}
	ser_close_all();
	return 0;
}

/* Every open port's reading, into snaps. Returns how many; a port that
 * stops answering is closed (quiet: without a word). */
static int ser_read_all(struct wv_snap *snaps, int quiet)
{
	int n = 0;

	for (int i = 0; i < g_nports; i++) {
		struct wv_port *p = &g_ports[i];

		if (p->fd < 0)
			continue;
		if (ser_sample(p, &snaps[n]) < 0) {
			if (!quiet)
				fprintf(stderr, "wireviewctl: %s: no reading from the device\n",
					p->tty);
			ser_close(p);
			continue;
		}
		if (g_nports > 1) {
			size_t ul = strlen(p->uid_hex);

			snprintf(snaps[n].source, sizeof(snaps[n].source), "serial %s",
				 ul > 4 ? p->uid_hex + ul - 4 : p->uid_hex);
		}
		n++;
	}
	return n;
}

/* ---------- sensors --format ---------- */

/*
 * The fields --format offers: every name "sensors" prints, with its unit
 * suffix in the base unit (_mv -> _v, _ma -> _a, _uw -> _w, _mc -> _c,
 * _uj -> _j), plus energy_wh and max_pin_current_a. A field the device
 * does not report prints as "-".
 */
struct fmt_field {
	char   name[32];
	double v;
	int    have;
	int    prec;	/* default decimals */
};

#define FMT_MAXFIELD 48

static int fmt_add(struct fmt_field *f, int n, const char *label, const char *from,
		   const char *to, double v, int have, int prec)
{
	size_t l = strlen(label), fl = strlen(from);

	if (n >= FMT_MAXFIELD)
		return n;
	if (from[0] && l > fl && strcmp(label + l - fl, from) == 0)
		snprintf(f[n].name, sizeof(f[n].name), "%.*s%s", (int)(l - fl), label, to);
	else
		snprintf(f[n].name, sizeof(f[n].name), "%s", label);
	f[n].v = v;
	f[n].have = have;
	f[n].prec = prec;
	return n + 1;
}

static int snap_fields(const struct wv_snap *s, struct fmt_field *f)
{
	int n = 0;
	double maxpin = 0;

	for (int i = 0; i < 8; i++)
		n = fmt_add(f, n, in_labels[i], "_mv", "_v", s->in_mv[i] / 1000.0,
			    !!(s->have_in & (1u << i)), 2);
	for (int i = 0; i < 7; i++)
		n = fmt_add(f, n, curr_labels[i], "_ma", "_a", s->curr_ma[i] / 1000.0,
			    !!(s->have_curr & (1u << i)), 2);
	for (int i = 0; i < 7; i++)
		n = fmt_add(f, n, power_labels[i], "_uw", "_w", s->power_uw[i] / 1e6,
			    !!(s->have_power & (1u << i)), 1);
	for (int i = 0; i < 4; i++)
		n = fmt_add(f, n, temp_labels[i], "_mc", "_c", s->temp_mc[i] / 1000.0,
			    !!(s->have_temp & (1u << i)), 1);
	n = fmt_add(f, n, "fan_duty", "", "", s->fan, s->fan >= 0, 0);
	n = fmt_add(f, n, "fault_status", "", "", s->fault_status, s->have_fault_status, 0);
	n = fmt_add(f, n, "fault_log", "", "", s->fault_log, s->have_fault_log, 0);
	n = fmt_add(f, n, "psu_cap_w", "", "", s->psu_cap_w, s->psu_cap_w > 0, 0);
	n = fmt_add(f, n, "energy_j", "", "", s->energy_uj / 1e6, s->have_energy, 0);
	n = fmt_add(f, n, "energy_wh", "", "", s->energy_uj / 3.6e9, s->have_energy, 2);
	for (int i = 0; i < 6; i++)
		if (s->curr_ma[i] / 1000.0 > maxpin)
			maxpin = s->curr_ma[i] / 1000.0;
	n = fmt_add(f, n, "max_pin_current_a", "", "", maxpin,
		    (s->have_curr & 0x3F) == 0x3F, 2);
	return n;
}

/*
 * Expand fmt for s into out: {name} is a field, {name:N} the same with N
 * decimals (0-6), {{ and }} are literal braces. Returns 0, or -1 with
 * *bad pointing at the offending text (an unknown field, a bad decimal
 * count, an unclosed brace).
 */
static int format_snap(const char *fmt, const struct wv_snap *s, char *out,
		       size_t cap, const char **bad)
{
	struct fmt_field f[FMT_MAXFIELD];
	int nf = snap_fields(s, f);
	size_t o = 0;

#define FMT_PUT(str, len) do {						\
		size_t l_ = (len);					\
		if (o + l_ < cap) { memcpy(out + o, (str), l_); o += l_; } \
	} while (0)

	for (const char *c = fmt; *c; c++) {
		if ((c[0] == '{' && c[1] == '{') || (c[0] == '}' && c[1] == '}')) {
			FMT_PUT(c, 1);
			c++;
			continue;
		}
		if (*c != '{') {
			FMT_PUT(c, 1);
			continue;
		}
		const char *end = strchr(c, '}'), *colon;
		size_t nl;
		int prec = -1, k;

		if (!end) {
			*bad = c;
			return -1;
		}
		colon = memchr(c, ':', (size_t)(end - c));
		nl = (size_t)((colon ? colon : end) - c - 1);
		if (colon) {
			if (end - colon != 2 || colon[1] < '0' || colon[1] > '6') {
				*bad = c;
				return -1;
			}
			prec = colon[1] - '0';
		}
		for (k = 0; k < nf; k++)
			if (strlen(f[k].name) == nl && strncmp(f[k].name, c + 1, nl) == 0)
				break;
		if (k == nf) {
			*bad = c;
			return -1;
		}
		if (f[k].have) {
			char num[48];
			int l = snprintf(num, sizeof(num), "%.*f",
					 prec >= 0 ? prec : f[k].prec, f[k].v);

			FMT_PUT(num, (size_t)l);
		} else {
			FMT_PUT("-", 1);
		}
		c = end;
	}
#undef FMT_PUT
	out[o] = '\0';
	return 0;
}

/* Check fmt before anything is read: 0, or 1 after saying what is wrong. */
static int format_check(const char *fmt)
{
	struct wv_snap s;
	char out[16];
	const char *bad = NULL;

	memset(&s, 0, sizeof(s));
	if (format_snap(fmt, &s, out, sizeof(out), &bad) == 0)
		return 0;
	fprintf(stderr, "wireviewctl: sensors --format: bad field at '%.24s'\n"
		"Fields: {name} or {name:N} (N decimals, 0-6), {{ and }} for braces.\n"
		"Names:", bad);
	struct fmt_field f[FMT_MAXFIELD];
	int nf = snap_fields(&s, f);
	for (int i = 0; i < nf; i++)
		fprintf(stderr, "%s%s", i % 4 ? " " : "\n  ", f[i].name);
	fprintf(stderr, "\n");
	return 1;
}

/* ---------- sensors output (plain and JSON, from one snapshot) ---------- */

static void print_sensors_plain(FILE *f, const struct wv_snap *s)
{
	for (int i = 0; i < 8; i++)
		if (s->have_in & (1u << i))
			fprintf(f, "%s: %lld\n", in_labels[i], s->in_mv[i]);
	for (int i = 0; i < 7; i++)
		if (s->have_curr & (1u << i))
			fprintf(f, "%s: %lld\n", curr_labels[i], s->curr_ma[i]);
	for (int i = 0; i < 7; i++)
		if (s->have_power & (1u << i))
			fprintf(f, "%s: %lld\n", power_labels[i], s->power_uw[i]);
	for (int i = 0; i < 4; i++)
		if (s->have_temp & (1u << i))
			fprintf(f, "%s: %lld\n", temp_labels[i], s->temp_mc[i]);
	if (s->fan >= 0)
		fprintf(f, "fan_duty: %d\n", s->fan);
	if (s->have_fault_status)
		fprintf(f, "fault_status: %u\n", s->fault_status);
	if (s->have_fault_log)
		fprintf(f, "fault_log: %u\n", s->fault_log);
	if (s->psu_cap_w > 0)
		fprintf(f, "psu_cap: %dW\n", s->psu_cap_w);
	else if (s->psu_cap_w == 0)
		fprintf(f, "psu_cap: unknown\n");
	if (s->have_energy)
		fprintf(f, "energy_uj: %lld\n", s->energy_uj);
	for (int i = 0; i < WV_NALARM; i++)
		if (s->alarm[i] >= 0)
			fprintf(f, "alarm_%s: %d\n", alarm_attrs[i].name, s->alarm[i]);
}

/*
 * Escape a string for a JSON string literal, exactly as wireviewd does:
 * '"' and '\\' are backslash-escaped, control characters become \u00XX and
 * bytes >= 0x80 become '?'. Always NUL-terminates, never splits an escape.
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

/*
 * Same schema as wireviewd's GET /sensors, with the values computed the same
 * way (sums from the pins, absent temperatures as 0.0), plus "energyJ" when
 * the module has energy1_input. s == NULL (no hwmon device) gives an empty
 * device list, like the daemon with no device. id, fwVer and buildString come
 * from the daemon socket and are "" when it cannot be reached; "connected"
 * is false when the module has no fresh readings.
 */
static void print_sensors_json(FILE *f, const struct wv_snap *snaps, int nsnap)
{
	char host[64] = "wireview";
	gethostname(host, sizeof(host) - 1);
	host[sizeof(host) - 1] = '\0';
	char host_js[sizeof(host) * 6];
	json_escape(host, host_js, sizeof(host_js));

	fprintf(f, "{\"host\":\"%s\",\"appVersion\":\"wireviewctl\",\"devices\":[", host_js);
	for (int k = 0; k < nsnap; k++) {
		const struct wv_snap *s = &snaps[k];

		if (k)
			fprintf(f, ",");
		char ts[32];
		time_t now = time(NULL);
		struct tm tmv;
		gmtime_r(&now, &tmv);
		strftime(ts, sizeof(ts), "%Y-%m-%dT%H:%M:%SZ", &tmv);

		char name_js[sizeof(s->name) * 6], uid_js[sizeof(s->uid) * 6];
		char fw_js[sizeof(s->fw) * 6], build_js[sizeof(s->build) * 6];
		char hwrev_js[sizeof(s->hwrev) * 6];
		json_escape(s->name, name_js, sizeof(name_js));
		json_escape(s->hwrev, hwrev_js, sizeof(hwrev_js));
		json_escape(s->uid, uid_js, sizeof(uid_js));
		json_escape(s->fw, fw_js, sizeof(fw_js));
		json_escape(s->build, build_js, sizeof(build_js));

		double pv[6], pc[6], sum_p = 0, sum_c = 0, t[4];
		for (int i = 0; i < 6; i++) {
			pv[i] = s->in_mv[i] / 1000.0;
			pc[i] = s->curr_ma[i] / 1000.0;
			sum_p += pv[i] * pc[i];
			sum_c += pc[i];
		}
		for (int i = 0; i < 4; i++)
			t[i] = (s->have_temp & (1u << i)) ? s->temp_mc[i] / 1000.0 : -100.0;

		fprintf(f, "{\"id\":\"%s\",\"name\":\"%s\",\"connected\":%s,"
		       "\"hwRev\":\"%s\",\"fwVer\":\"%s\",\"buildString\":\"%s\",\"timestamp\":\"%s\","
		       "\"pinVoltage\":[%.3f,%.3f,%.3f,%.3f,%.3f,%.3f],"
		       "\"pinCurrent\":[%.3f,%.3f,%.3f,%.3f,%.3f,%.3f],"
		       "\"tempInC\":%.1f,\"tempOutC\":%.1f,\"ext1C\":%.1f,\"ext2C\":%.1f,"
		       "\"psuCapW\":%d,",
		       uid_js, name_js, s->ok ? "true" : "false",
		       hwrev_js, fw_js, build_js, ts,
		       pv[0], pv[1], pv[2], pv[3], pv[4], pv[5],
		       pc[0], pc[1], pc[2], pc[3], pc[4], pc[5],
		       t[0], t[1], t[2], t[3],
		       s->psu_cap_w > 0 ? s->psu_cap_w : 0);
		/* No "fan" when there is no fan duty, as wireviewd writes it. */
		if (s->fan >= 0)
			fprintf(f, "\"fan\":%d,", s->fan);
		fprintf(f, "\"faultStatus\":%u,\"faultLog\":%u,"
		       "\"sumCurrentA\":%.3f,\"sumPowerW\":%.3f",
		       s->fault_status, s->fault_log, sum_c, sum_p);
		if (s->have_energy)
			fprintf(f, ",\"energyJ\":%.3f", s->energy_uj / 1e6);
		fprintf(f, "}");
	}
	fprintf(f, "]}\n");
}

/* One "sensors" reading of the devices addressed, as --json, --format or
 * the plain lines, into f. Returns 0, or 1 when there was nothing to show
 * (after saying why on stderr). */
static int sensors_render(FILE *f, int json, const char *fmt)
{
	static struct wv_snap all[WV_MAXDEV];
	char line[1024];
	const char *bad;
	int n;

	if (g_host) {
		/* --json passes the daemon's own document through unchanged. */
		static char body[65536];
		struct wv_snap s;

		if (remote_get_sensors(body, sizeof(body)) < 0)
			return 1;
		n = remote_pick(body, &s);
		if (json) {
			size_t l = strlen(body);
			fprintf(f, "%s%s", body, l && body[l - 1] == '\n' ? "" : "\n");
		}
		if (n < 1) {
			fprintf(stderr, "wireviewctl: %s: device not connected\n", g_host);
			return 1;
		}
		if (!json) {
			if (!s.ok)
				fprintf(stderr, "wireviewctl: %s: the device reports connected=false; "
					"these readings may be stale\n", g_host);
			if (fmt) {
				format_snap(fmt, &s, line, sizeof(line), &bad);
				fprintf(f, "%s\n", line);
			} else {
				print_sensors_plain(f, &s);
			}
		}
		return 0;
	}

	if (g_serial) {
		n = ser_read_all(all, 0);
		if (n == 0) {
			if (json)
				print_sensors_json(f, NULL, 0);
			return 1;
		}
	} else if (g_sel_set) {
		/* With --device, that device; else every local device. */
		n = read_local(&all[0]) == 0;
	} else {
		n = read_local_all(all, WV_MAXDEV);
		if (n == 1)
			snprintf(all[0].source, sizeof(all[0].source), "local");
	}
	if (n == 0) {
		if (g_sel_set)
			fprintf(stderr, "wireviewctl: no hwmon instance for the device chosen "
				"with --device\n");
		else
			fprintf(stderr, "wireviewctl: wireview hwmon device not found\n"
				"Is the wireview_hwmon module loaded? Without it, try --serial.\n");
		if (json)
			print_sensors_json(f, NULL, 0);
		return 1;
	}
	if (json) {
		print_sensors_json(f, all, n);
		return 0;
	}
	for (int i = 0; i < n; i++) {
		if (fmt) {
			/* One line per device, by index. */
			format_snap(fmt, &all[i], line, sizeof(line), &bad);
			fprintf(f, "%s\n", line);
			continue;
		}
		/* One device prints as it always has; several get a header
		 * line each and a blank line between them. */
		if (n > 1)
			fprintf(f, "%sdevice: %d %s %s\n", i ? "\n" : "", all[i].instance,
				all[i].uid[0] ? all[i].uid : "-", all[i].name);
		print_sensors_plain(f, &all[i]);
	}
	return 0;
}

/* Replace path with data in one step (a temp file renamed over it), so a
 * reader never sees half of it. 0, or -1 with errno set. */
static int write_atomic(const char *path, const char *data, size_t len)
{
	char tmp[PATH_MAX];
	int fd, e;

	if (snprintf(tmp, sizeof(tmp), "%s.XXXXXX", path) >= (int)sizeof(tmp)) {
		errno = ENAMETOOLONG;
		return -1;
	}
	fd = mkstemp(tmp);
	if (fd < 0)
		return -1;
	if (fchmod(fd, 0644) < 0 || write_all(fd, data, len) < 0) {
		e = errno;
		close(fd);
		unlink(tmp);
		errno = e;
		return -1;
	}
	if (close(fd) < 0 || rename(tmp, path) < 0) {
		e = errno;
		unlink(tmp);
		errno = e;
		return -1;
	}
	return 0;
}

static int stderr_mute(void)
{
	int saved, nul;

	fflush(stderr);
	saved = dup(STDERR_FILENO);
	nul = open("/dev/null", O_WRONLY | O_CLOEXEC);
	if (nul >= 0) {
		dup2(nul, STDERR_FILENO);
		close(nul);
	}
	return saved;
}

static void stderr_restore(int saved)
{
	if (saved < 0)
		return;
	fflush(stderr);
	dup2(saved, STDERR_FILENO);
	close(saved);
}

static volatile sig_atomic_t g_watch_stop;
static void on_watch_sig(int s) { (void)s; g_watch_stop = 1; }

/*
 * sensors --watch: a reading every ms milliseconds until SIGINT or SIGTERM.
 * To stdout, or, with output, into that file, replaced whole each time and
 * left empty while there is no reading and after exit. With --serial the
 * ports stay open; a device that stops answering is looked for again (all
 * of them each time when none answers, else every 5 s). A failure is
 * reported once, until the readings are back.
 */
static int sensors_watch(int json, const char *fmt, const char *output, long ms)
{
	struct sigaction sa;
	struct timespec next, last_setup;
	int failing = 0, rc = 0;

	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = on_watch_sig;
	sigaction(SIGINT, &sa, NULL);
	sigaction(SIGTERM, &sa, NULL);
	clock_gettime(CLOCK_MONOTONIC, &next);
	last_setup = next;
	if (g_serial)
		ser_setup(0);

	while (!g_watch_stop) {
		char *buf = NULL;
		size_t len = 0;
		FILE *m;
		int bad, saved;

		if (g_serial) {
			int open_ports = 0;

			for (int i = 0; i < g_nports; i++)
				open_ports += g_ports[i].fd >= 0;
			if (open_ports == 0 ||
			    (open_ports < g_nports && ms_since(&last_setup) >= 5000)) {
				saved = failing ? stderr_mute() : -1;
				ser_setup(failing);
				stderr_restore(saved);
				clock_gettime(CLOCK_MONOTONIC, &last_setup);
			}
		}

		m = open_memstream(&buf, &len);
		if (!m) {
			perror("wireviewctl: open_memstream");
			return 1;
		}
		saved = failing ? stderr_mute() : -1;
		bad = sensors_render(m, json, fmt);
		stderr_restore(saved);
		fclose(m);
		if (bad && !failing)
			fprintf(stderr, "wireviewctl: no reading; trying again every %ld ms\n", ms);
		else if (!bad && failing)
			fprintf(stderr, "wireviewctl: reading again\n");
		failing = bad;

		if (output) {
			if (write_atomic(output, bad ? "" : buf, bad ? 0 : len) < 0) {
				fprintf(stderr, "wireviewctl: %s: %s\n", output, strerror(errno));
				free(buf);
				rc = 1;
				break;
			}
		} else if (!bad) {
			/* Plain readings are several lines: a blank line
			 * between two. */
			fwrite(buf, 1, len, stdout);
			if (!json && !fmt)
				putchar('\n');
			fflush(stdout);
		}
		free(buf);

		next.tv_sec += ms / 1000;
		next.tv_nsec += (ms % 1000) * 1000000L;
		if (next.tv_nsec >= 1000000000L) {
			next.tv_sec++;
			next.tv_nsec -= 1000000000L;
		}
		struct timespec now;
		clock_gettime(CLOCK_MONOTONIC, &now);
		if (now.tv_sec > next.tv_sec ||
		    (now.tv_sec == next.tv_sec && now.tv_nsec > next.tv_nsec))
			next = now;	/* late: no catching up */
		while (!g_watch_stop &&
		       clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &next, NULL) == EINTR)
			;
	}
	if (output && rc == 0)
		write_atomic(output, "", 0);	/* no stale reading after exit */
	ser_close_all();
	return rc;
}

/* Option value: "--opt VALUE" or "--opt=VALUE". NULL if argv[*i] is not
 * opt; *missing is set when the value is missing. */
static const char *opt_value(int argc, char **argv, int *i, const char *opt,
			     int *missing)
{
	size_t l = strlen(opt);

	if (strncmp(argv[*i], opt, l) != 0)
		return NULL;
	if (argv[*i][l] == '=')
		return argv[*i] + l + 1;
	if (argv[*i][l] != '\0')
		return NULL;
	if (*i + 1 >= argc) {
		*missing = 1;
		return NULL;
	}
	return argv[++*i];
}

static int cmd_sensors(int argc, char **argv)
{
	const char *fmt = NULL, *output = NULL, *watch = NULL, *v;
	int json = 0, missing = 0, rc;
	long ms = 0;

	for (int i = 2; i < argc; i++) {
		if (strcmp(argv[i], "--json") == 0) {
			json = 1;
		} else if ((v = opt_value(argc, argv, &i, "--format", &missing))) {
			fmt = v;
		} else if ((v = opt_value(argc, argv, &i, "--watch", &missing))) {
			watch = v;
		} else if ((v = opt_value(argc, argv, &i, "--output", &missing))) {
			output = v;
		} else if (missing) {
			fprintf(stderr, "wireviewctl: sensors: %s needs a value\n", argv[i]);
			return 1;
		} else {
			fprintf(stderr, "wireviewctl: sensors: unknown option '%s'\n", argv[i]);
			return 1;
		}
	}
	if (json && fmt) {
		fprintf(stderr, "wireviewctl: sensors: --json and --format exclude each other\n");
		return 1;
	}
	if (fmt && format_check(fmt))
		return 1;
	if (output && !output[0]) {
		fprintf(stderr, "wireviewctl: sensors: --output needs a file name\n");
		return 1;
	}
	if (watch) {
		char *end;

		errno = 0;
		ms = strtol(watch, &end, 10);
		if (errno || end == watch || *end || ms < 100 || ms > 3600000) {
			fprintf(stderr, "wireviewctl: sensors: --watch takes milliseconds, "
				"100 to 3600000\n");
			return 1;
		}
		return sensors_watch(json, fmt, output, ms);
	}

	if (g_serial && ser_setup(0) < 0) {
		if (json)
			print_sensors_json(stdout, NULL, 0);
		return 1;
	}
	if (output) {
		char *buf = NULL;
		size_t len = 0;
		FILE *m = open_memstream(&buf, &len);

		if (!m) {
			perror("wireviewctl: open_memstream");
			ser_close_all();
			return 1;
		}
		rc = sensors_render(m, json, fmt);
		fclose(m);
		if (write_atomic(output, rc ? "" : buf, rc ? 0 : len) < 0) {
			fprintf(stderr, "wireviewctl: %s: %s\n", output, strerror(errno));
			rc = 1;
		}
		free(buf);
	} else {
		rc = sensors_render(stdout, json, fmt);
	}
	ser_close_all();
	return rc;
}

/* ---------- top drawing ---------- */

static const char *bar_color(double frac)
{
	if (frac >= 0.85) return ESC "[91m";
	if (frac >= 0.60) return ESC "[93m";
	return ESC "[92m";
}
static void print_bar(double frac, int width)
{
	if (frac < 0) frac = 0;
	if (frac > 1) frac = 1;
	int fill = (int)(frac * width + 0.5);
	fputs(bar_color(frac), stdout);
	for (int i = 0; i < fill; i++) fputs(BLK, stdout);
	fputs(ESC "[90m", stdout);
	for (int i = fill; i < width; i++) fputs(SHADE, stdout);
	fputs(ESC "[0m", stdout);
}

static void draw_panel(const struct wv_snap *s)
{
	if (!s->ok) {
		printf(ESC "[91m" TL HR " %s " HR " offline" ESC "[0m\n\n", s->source);
		return;
	}

	printf(ESC "[96m" TL HR " " ESC "[1m%s" ESC "[0;96m " HR " %s", s->source, s->name);
	if (s->fw[0]) printf(" " HR " fw%s", s->fw);
	if (s->psu_cap_w > 0) printf(" " HR " cap %dW", s->psu_cap_w);
	printf(ESC "[0m\n");

	double pin_v[6], pin_c[6];
	for (int p = 0; p < 6; p++) {
		pin_v[p] = s->in_mv[p] / 1000.0;
		pin_c[p] = s->curr_ma[p] / 1000.0;
	}
	double sum_w = s->power_uw[0] / 1e6, sum_a = s->curr_ma[6] / 1000.0;

	/* A reading the source did not provide (a remote document without
	 * the key) shows as "--", never as 0. */
	double cap = s->psu_cap_w > 0 ? s->psu_cap_w : 300.0;
	printf(ESC "[96m" VB ESC "[0m Power   ");
	print_bar((s->have_power & 1u) ? sum_w / cap : 0, 28);
	if (s->have_power & 1u)
		printf("  %7.1f W", sum_w);
	else
		printf("       -- W");
	if (s->have_energy)
		printf("  %10.3f Wh", s->energy_uj / 3.6e9);
	printf("\n");
	printf(ESC "[96m" VB ESC "[0m Current ");
	print_bar((s->have_curr & 0x40u) ? sum_a / (cap / 12.0) : 0, 28);
	if (s->have_curr & 0x40u)
		printf("  %7.2f A\n", sum_a);
	else
		printf("       -- A\n");

	/* per-pin breakdown, one metric per row so each is easy to scan/compare */
	printf(ESC "[96m" VB ESC "[0;90m Pin   ");
	for (int p = 0; p < 6; p++) printf("%8d", p + 1);
	printf(ESC "[0m\n");
	printf(ESC "[96m" VB ESC "[0m Volts ");
	for (int p = 0; p < 6; p++)
		if (s->have_in & (1u << p)) printf("%8.2f", pin_v[p]);
		else printf("%8s", "--");
	printf("\n");
	printf(ESC "[96m" VB ESC "[0m Amps  ");
	for (int p = 0; p < 6; p++)
		if (s->have_curr & (1u << p)) printf("%8.2f", pin_c[p]);
		else printf("%8s", "--");
	printf("\n");
	printf(ESC "[96m" VB ESC "[0m Watts ");
	for (int p = 0; p < 6; p++)
		if ((s->have_in & s->have_curr) & (1u << p)) printf("%8.1f", pin_v[p] * pin_c[p]);
		else printf("%8s", "--");
	printf("\n");

	printf(ESC "[96m" VB ESC "[0m Temp   ");
	static const char *tn[] = { "In", "Out", "E1", "E2" };
	for (int t = 0; t < 4; t++) {
		if (!(s->have_temp & (1u << t)))
			printf("%s -- ", tn[t]);
		else
			printf("%s %.1f" DEG " ", tn[t], s->temp_mc[t] / 1000.0);
	}
	if (s->fan >= 0) printf("  Fan %d%%", s->fan);
	else printf("  Fan --");
	if (!s->have_fault_status && !s->have_fault_log)
		printf("  Faults --");
	else if (s->fault_status || s->fault_log) {
		char st[12] = "--", lg[12] = "--";
		if (s->have_fault_status) snprintf(st, sizeof(st), "0x%X", s->fault_status);
		if (s->have_fault_log) snprintf(lg, sizeof(lg), "0x%X", s->fault_log);
		printf("  " ESC "[91mFaults %s/%s" ESC "[0m", st, lg);
	} else
		printf("  " ESC "[92mFaults none" ESC "[0m");
	printf("\n" ESC "[96m" BL HR ESC "[0m\n\n");
}

static volatile sig_atomic_t g_quit = 0;
static struct termios g_orig_termios;
static int g_termios_saved = 0;

static void on_sig(int s) { (void)s; g_quit = 1; }
static void term_restore(void)
{
	if (g_termios_saved) tcsetattr(STDIN_FILENO, TCSANOW, &g_orig_termios);
	printf(ESC "[?25h" ESC "[?1049l");
	fflush(stdout);
}

/* Append a host unless it is already listed (hosts file, global --host and
 * top's --host may name the same one). */
static void add_top_host(char hosts[][80], int *nhost, const char *h)
{
	if (*nhost >= WV_MAXHOST || !h[0])
		return;
	for (int i = 0; i < *nhost; i++)
		if (strcmp(hosts[i], h) == 0)
			return;
	snprintf(hosts[(*nhost)++], 80, "%s", h);
}

static int cmd_top(int argc, char **argv)
{
	char hosts[WV_MAXHOST][80];
	int nhost = 0;
	int interval_ms = 1000;
	int watch_stdin = 1;	/* q to quit; cleared once stdin hits EOF */

	FILE *f = fopen("/etc/wireview/hosts", "r");
	if (f) {
		char line[100];
		while (fgets(line, sizeof(line), f) && nhost < WV_MAXHOST) {
			size_t l = strlen(line);
			while (l && (line[l-1] == '\n' || line[l-1] == '\r' || line[l-1] == ' ')) line[--l] = '\0';
			char *t = line;
			while (*t == ' ' || *t == '\t') t++;
			if (*t && *t != '#') add_top_host(hosts, &nhost, t);
		}
		fclose(f);
	}
	/* The global --host (before "top") adds one more host; top's own
	 * --host after the command still works and may repeat. */
	if (g_host)
		add_top_host(hosts, &nhost, g_host);
	for (int i = 2; i < argc; i++) {
		if (strcmp(argv[i], "--host") == 0 && i + 1 < argc) {
			/* one flag may carry several hosts: --host a,b c */
			char *tok = strtok(argv[++i], ", ");
			while (tok) {
				add_top_host(hosts, &nhost, tok);
				tok = strtok(NULL, ", ");
			}
		} else if (strcmp(argv[i], "--interval") == 0 && i + 1 < argc)
			interval_ms = atoi(argv[++i]);
	}
	if (interval_ms < 200) interval_ms = 200;

	signal(SIGINT, on_sig);
	signal(SIGTERM, on_sig);
	if (isatty(STDIN_FILENO)) {
		tcgetattr(STDIN_FILENO, &g_orig_termios);
		g_termios_saved = 1;
		struct termios raw = g_orig_termios;
		raw.c_lflag &= ~(ICANON | ECHO);
		raw.c_cc[VMIN] = 0;
		raw.c_cc[VTIME] = 0;
		tcsetattr(STDIN_FILENO, TCSANOW, &raw);
	}
	printf(ESC "[?1049h" ESC "[?25l");

	while (!g_quit) {
		struct wv_snap snaps[WV_MAXDEV];
		int n = 0;
		n += read_local_all(snaps, WV_MAXDEV);
		for (int h = 0; h < nhost && n < WV_MAXDEV; h++) {
			static char buf[16384];
			if (http_get_sensors(hosts[h], buf, sizeof(buf)) == 0) {
				n += parse_remote(hosts[h], buf, snaps + n, WV_MAXDEV - n);
			} else {
				memset(&snaps[n], 0, sizeof(snaps[n]));
				snprintf(snaps[n].source, sizeof(snaps[n].source), "%s", hosts[h]);
				snaps[n].ok = 0;
				n++;
			}
		}

		printf(ESC "[H" ESC "[2J");
		time_t t = time(NULL);
		struct tm tmv;
		localtime_r(&t, &tmv);
		char ts[16];
		strftime(ts, sizeof(ts), "%H:%M:%S", &tmv);
		printf(ESC "[1;96m WireView top" ESC "[0m  %d device%s  %s  refresh %.1fs  "
		       ESC "[90mq to quit" ESC "[0m\n\n",
		       n, n == 1 ? "" : "s", ts, interval_ms / 1000.0);
		for (int i = 0; i < n; i++)
			draw_panel(&snaps[i]);
		fflush(stdout);

		/* poll() ignores a negative fd, so once stdin is gone this
		 * is a plain interval sleep. */
		struct pollfd pfd = { .fd = watch_stdin ? STDIN_FILENO : -1,
				      .events = POLLIN };
		if (poll(&pfd, 1, interval_ms) == 1) {
			char c;
			ssize_t r = read(STDIN_FILENO, &c, 1);
			if (r == 1 && (c == 'q' || c == 'Q'))
				break;
			/* EOF (</dev/null, closed pipe, hung-up tty) stays
			 * readable forever: stop watching or we spin. */
			if (r == 0 || (r < 0 && errno != EINTR && errno != EAGAIN))
				watch_stdin = 0;
		}
	}
	term_restore();
	return 0;
}

/* ---------- Daemon settings (config) ---------- */

/*
 * "wireviewctl config" shows and edits wireviewd's settings file and asks
 * the daemon to apply it (WCMD_RELOAD_CONFIG). The packages make the file
 * root:wireview 0660 in a root:wireview 0750 directory: group members can
 * rewrite it in place but not create or rename files next to it, so it is
 * never replaced through a temporary file. Local only: the daemon's LAN
 * listener has no settings endpoint.
 */
#ifndef CONFIG_PATH
#define CONFIG_PATH "/etc/wireview/config"
#endif

static const char *g_config_path = CONFIG_PATH;	/* a variable for the tests */

/* The keys wireviewd reads, in the order of the installed sample. */
static const char *const cfg_keys[] = {
	"remote_enabled", "port", "bind", "secret", "log_days",
};
#define CFG_NKEYS   5
#define CFG_REMOTE  0	/* indexes into cfg_keys */
#define CFG_PORT    1
#define CFG_BIND    2
#define CFG_SECRET  3
#define CFG_LOGDAYS 4
#define CFG_VALMAX 192		/* wireviewd reads lines of up to 191 bytes */
#define CFG_SECRET_MAX 127	/* wireviewd keeps this much of a secret */
#define CFG_FILE_MAX (64 * 1024)

static const char *const cfg_defaults[CFG_NKEYS] = { "0", "9876", "", "", "14" };

static int cfg_key_index(const char *k)
{
	for (int i = 0; i < CFG_NKEYS; i++)
		if (strcmp(k, cfg_keys[i]) == 0)
			return i;
	return -1;
}

/* wireviewd's truthy(): only the first character counts. */
static int cfg_truthy(const char *s)
{
	return s[0] == '1' || s[0] == 't' || s[0] == 'T' || s[0] == 'y' || s[0] == 'Y';
}

enum { CFG_LINE_NONE, CFG_LINE_KV, CFG_LINE_BARE };

/*
 * Split one line (no newline) the way wireviewd's config_read() does:
 * blank and '#' lines are CFG_LINE_NONE, "key = value" is CFG_LINE_KV with
 * blanks trimmed around the key and the value, and anything else is
 * CFG_LINE_BARE (a secret, in the old one-line format), its text in val.
 */
static int cfg_split(const char *line, size_t len, char *key, size_t kcap,
		     char *val, size_t vcap)
{
	while (len && (line[len - 1] == '\r' || line[len - 1] == ' ' ||
		       line[len - 1] == '\t'))
		len--;
	while (len && (*line == ' ' || *line == '\t')) {
		line++;
		len--;
	}
	key[0] = val[0] = '\0';
	if (len == 0 || *line == '#')
		return CFG_LINE_NONE;

	const char *eq = memchr(line, '=', len);
	if (!eq) {
		snprintf(val, vcap, "%.*s", (int)len, line);
		return CFG_LINE_BARE;
	}
	const char *kend = eq;
	while (kend > line && (kend[-1] == ' ' || kend[-1] == '\t'))
		kend--;
	snprintf(key, kcap, "%.*s", (int)(kend - line), line);
	const char *v = eq + 1, *end = line + len;
	while (v < end && (*v == ' ' || *v == '\t'))
		v++;
	snprintf(val, vcap, "%.*s", (int)(end - v), v);
	return CFG_LINE_KV;
}

/* The index of the known key a commented-out line sets ("#bind=",
 * "# secret = x", as the sample has them), or -1. */
static int cfg_commented_key(const char *line, size_t len)
{
	char key[64], val[8];

	while (len && (*line == ' ' || *line == '\t')) {
		line++;
		len--;
	}
	if (len == 0 || *line != '#')
		return -1;
	line++;
	len--;
	if (cfg_split(line, len, key, sizeof(key), val, sizeof(val)) != CFG_LINE_KV)
		return -1;
	return cfg_key_index(key);
}

/* Which known key line (index) an active line sets, -1 for none. A bare
 * line counts as a secret line. */
static int cfg_line_key(const char *line, size_t len)
{
	char key[64], val[8];

	switch (cfg_split(line, len, key, sizeof(key), val, sizeof(val))) {
	case CFG_LINE_KV:
		return cfg_key_index(key);
	case CFG_LINE_BARE:
		return CFG_SECRET;
	default:
		return -1;
	}
}

/* The next line of text from *pos: its start and length without the
 * newline. Returns 0 at the end. */
static int cfg_next_line(const char *text, size_t *pos, const char **line, size_t *len)
{
	const char *s = text + *pos;

	if (!*s)
		return 0;
	const char *nl = strchr(s, '\n');
	*line = s;
	*len = nl ? (size_t)(nl - s) : strlen(s);
	*pos += *len + (nl ? 1 : 0);
	return 1;
}

/*
 * Print the settings wireviewd takes from text as key=value lines: the
 * known keys in the sample's order with the value the daemon would use
 * (the default when the file leaves a key out or has an unusable value,
 * the last line of a key, except the secret, where the first non-empty
 * one wins, as wireviewd reads it), then key=value lines with other keys
 * as they are. The secret is masked unless show_secret.
 */
static void cfg_show(const char *text, int show_secret, FILE *out)
{
	char eff[CFG_NKEYS][CFG_VALMAX];
	char key[CFG_VALMAX], val[CFG_VALMAX];
	const char *line;
	size_t len, pos = 0;

	for (int i = 0; i < CFG_NKEYS; i++)
		snprintf(eff[i], sizeof(eff[i]), "%s", cfg_defaults[i]);

	while (cfg_next_line(text, &pos, &line, &len)) {
		int t = cfg_split(line, len, key, sizeof(key), val, sizeof(val));
		int k = t == CFG_LINE_KV ? cfg_key_index(key) :
			t == CFG_LINE_BARE ? CFG_SECRET : -1;

		if (k < 0)
			continue;
		if (k == CFG_REMOTE) {
			snprintf(eff[k], sizeof(eff[k]), "%d", cfg_truthy(val));
		} else if (k == CFG_PORT) {
			int p = atoi(val);
			if (p > 0 && p < 65536)
				snprintf(eff[k], sizeof(eff[k]), "%d", p);
		} else if (k == CFG_BIND) {
			snprintf(eff[k], sizeof(eff[k]), "%s", val);
		} else if (k == CFG_SECRET) {
			if (!eff[k][0])
				snprintf(eff[k], sizeof(eff[k]), "%.*s", CFG_SECRET_MAX, val);
		} else {
			snprintf(eff[k], sizeof(eff[k]), "%d", atoi(val));
		}
	}

	for (int i = 0; i < CFG_NKEYS; i++) {
		if (i == CFG_SECRET && !show_secret && eff[i][0])
			fprintf(out, "%s=********\n", cfg_keys[i]);
		else
			fprintf(out, "%s=%s\n", cfg_keys[i], eff[i]);
	}

	pos = 0;
	while (cfg_next_line(text, &pos, &line, &len))
		if (cfg_split(line, len, key, sizeof(key), val, sizeof(val)) == CFG_LINE_KV &&
		    cfg_key_index(key) < 0)
			fprintf(out, "%s=%s\n", key, val);
	explicit_bzero(eff, sizeof(eff));
	explicit_bzero(val, sizeof(val));
}

static int cfg_digits(const char *s)
{
	if (!*s)
		return 0;
	for (; *s; s++)
		if (*s < '0' || *s > '9')
			return 0;
	return 1;
}

/*
 * Check the value for cfg_keys[k] and write its normalised form to out
 * (CFG_VALMAX bytes). Returns 0, or -1 after printing why. The limits are
 * what wireviewd accepts and runs with: a port below 1024 needs a
 * capability the service does not have, and a bind= that is not numeric
 * would leave the listener off.
 */
static int cfg_validate(int k, const char *v, char *out)
{
	switch (k) {
	case CFG_REMOTE: {
		static const char *const on[] = { "1", "on", "true" };
		static const char *const off[] = { "0", "off", "false" };

		for (int i = 0; i < 3; i++) {
			if (strcasecmp(v, on[i]) == 0) {
				snprintf(out, CFG_VALMAX, "1");
				return 0;
			}
			if (strcasecmp(v, off[i]) == 0) {
				snprintf(out, CFG_VALMAX, "0");
				return 0;
			}
		}
		fprintf(stderr, "wireviewctl: remote_enabled must be 0 or 1 (or on/off, true/false), not '%s'\n", v);
		return -1;
	}
	case CFG_PORT: {
		long p = cfg_digits(v) && strlen(v) <= 5 ? strtol(v, NULL, 10) : -1;

		if (p < 1024 || p > 65535) {
			fprintf(stderr, "wireviewctl: port must be a number from 1024 to 65535, not '%s'\n", v);
			return -1;
		}
		snprintf(out, CFG_VALMAX, "%ld", p);
		return 0;
	}
	case CFG_BIND: {
		struct addrinfo hints, *res;

		if (!*v) {
			out[0] = '\0';
			return 0;
		}
		memset(&hints, 0, sizeof(hints));
		hints.ai_family = AF_UNSPEC;
		hints.ai_socktype = SOCK_STREAM;
		hints.ai_flags = AI_NUMERICHOST;
		if (strlen(v) >= CFG_VALMAX || getaddrinfo(v, NULL, &hints, &res) != 0) {
			fprintf(stderr, "wireviewctl: bind must be empty (all addresses) or a numeric "
				"IPv4 or IPv6 address such as 127.0.0.1 or ::1, not '%s'\n", v);
			return -1;
		}
		freeaddrinfo(res);
		snprintf(out, CFG_VALMAX, "%s", v);
		return 0;
	}
	case CFG_SECRET: {
		size_t n = strlen(v);

		for (const char *p = v; *p; p++) {
			if ((unsigned char)*p < 0x20 || *p == 0x7f) {
				fprintf(stderr, "wireviewctl: secret must be one line of text, "
					"without control characters\n");
				return -1;
			}
		}
		/* wireviewd trims these, so the daemon and the clients that
		 * sign with the secret would disagree. */
		if (n && (v[0] == ' ' || v[n - 1] == ' ')) {
			fprintf(stderr, "wireviewctl: secret must not start or end with a space\n");
			return -1;
		}
		if (n > CFG_SECRET_MAX) {
			fprintf(stderr, "wireviewctl: secret is %zu bytes; wireviewd uses at most %d\n",
				n, CFG_SECRET_MAX);
			return -1;
		}
		snprintf(out, CFG_VALMAX, "%s", v);
		return 0;
	}
	default: {	/* CFG_LOGDAYS */
		long d = cfg_digits(v) && strlen(v) <= 4 ? strtol(v, NULL, 10) : -1;

		if (d < 0 || d > 3650) {
			fprintf(stderr, "wireviewctl: log_days must be a number from 0 (keep all) "
				"to 3650, not '%s'\n", v);
			return -1;
		}
		snprintf(out, CFG_VALMAX, "%ld", d);
		return 0;
	}
	}
}

/*
 * text with each key that has a vals[k] set to it. A key's line replaces
 * its first active line (for the secret, also a bare-line secret), or
 * else its first commented-out line ("#secret=" in the sample); further
 * active lines of that key are dropped, since wireviewd would otherwise
 * read one of them instead (a later port= wins, an earlier secret does).
 * A key the file has no line for is appended. Everything else (comments,
 * blank lines, unknown keys, the order) stays as it is. Returns a malloc'd
 * string, or NULL when out of memory.
 */
static char *cfg_rewrite(const char *text, const char *const vals[CFG_NKEYS])
{
	size_t first_active[CFG_NKEYS], first_commented[CFG_NKEYS], target[CFG_NKEYS];
	const size_t none = (size_t)-1;
	const char *line;
	size_t len, pos = 0, ln = 0, cap = strlen(text) + 1;

	for (int k = 0; k < CFG_NKEYS; k++) {
		first_active[k] = first_commented[k] = none;
		if (vals[k])
			cap += strlen(cfg_keys[k]) + strlen(vals[k]) + 3;
	}
	while (cfg_next_line(text, &pos, &line, &len)) {
		int k = cfg_line_key(line, len);
		int c = cfg_commented_key(line, len);

		if (k >= 0 && first_active[k] == none)
			first_active[k] = ln;
		if (c >= 0 && first_commented[c] == none)
			first_commented[c] = ln;
		ln++;
	}
	for (int k = 0; k < CFG_NKEYS; k++)
		target[k] = first_active[k] != none ? first_active[k] : first_commented[k];

	char *out = malloc(cap + 1);
	if (!out)
		return NULL;
	size_t o = 0;

	pos = ln = 0;
	while (cfg_next_line(text, &pos, &line, &len)) {
		int k = cfg_line_key(line, len), keep = 1;

		for (int j = 0; j < CFG_NKEYS; j++) {
			if (!vals[j])
				continue;
			if (target[j] == ln) {
				o += (size_t)sprintf(out + o, "%s=%s\n", cfg_keys[j], vals[j]);
				keep = 0;
				break;
			}
			if (k == j)
				keep = 0;	/* a later active line of a key being set */
		}
		if (keep) {
			memcpy(out + o, line, len);
			o += len;
			out[o++] = '\n';
		}
		ln++;
	}
	for (int k = 0; k < CFG_NKEYS; k++)
		if (vals[k] && target[k] == none)
			o += (size_t)sprintf(out + o, "%s=%s\n", cfg_keys[k], vals[k]);
	out[o] = '\0';
	return out;
}

/* Read all of fd (at most CFG_FILE_MAX bytes) into a malloc'd string. */
static char *cfg_slurp(int fd)
{
	char *buf = malloc(CFG_FILE_MAX + 1);
	size_t n = 0;

	if (!buf)
		return NULL;
	for (;;) {
		ssize_t r = read(fd, buf + n, CFG_FILE_MAX + 1 - n);
		if (r < 0 && errno == EINTR)
			continue;
		if (r < 0) {
			free(buf);
			return NULL;
		}
		if (r == 0)
			break;
		n += (size_t)r;
		if (n > CFG_FILE_MAX) {
			free(buf);
			errno = EFBIG;
			return NULL;
		}
	}
	buf[n] = '\0';
	return buf;
}

/* Why the file could not be opened. A member of the group whose login
 * session already carries it is on a daemon installed before 1.8, which
 * left /etc/wireview root-only; anyone else needs the group. */
static void cfg_access_hint(void)
{
	struct group *gr = getgrnam("wireview");
	if (gr) {
		gid_t gids[256];
		int n = getgroups((int)(sizeof(gids) / sizeof(gids[0])), gids);
		for (int i = 0; i < n; i++) {
			if (gids[i] == gr->gr_gid) {
				fprintf(stderr, "You are in the 'wireview' group, but /etc/wireview still has the root-only\n"
					"permissions of an older install. Upgrade the package, or as root run:\n"
					"  chgrp wireview /etc/wireview /etc/wireview/config\n"
					"  chmod 0750 /etc/wireview; chmod 0660 /etc/wireview/config\n");
				return;
			}
		}
	}
	fprintf(stderr, "Changing the daemon settings needs root or membership of the 'wireview' group:\n"
		"  sudo usermod -aG wireview $USER\n"
		"then log out and back in: file access goes by the groups of your login session.\n");
}

/* Ask wireviewd to re-read the file and print its answer. nodaemon_ok:
 * a daemon that is not running is fine (the file was just written), and
 * the message says when the change applies. Returns the exit status. */
static int cfg_reload(int nodaemon_ok)
{
	uint8_t status, *data;
	uint16_t len;
	int rc = sock_exchange(WCMD_RELOAD_CONFIG, NULL, 0, nodaemon_ok,
			       &status, &data, &len);

	if (rc == SOCK_NODAEMON && nodaemon_ok) {
		printf("%s written; wireviewd is not running: the change applies "
		       "when it starts\n", g_config_path);
		return 0;
	}
	if (rc < 0)
		return 1;

	int ret = 1;
	if (status == RESP_OK) {
		printf("config reloaded: %s\n", (char *)data);
		ret = 0;
	} else if (status == RESP_DENIED) {
		denied_message();
	} else if (status == RESP_ERROR && len > 0) {
		fprintf(stderr, "wireviewctl: config reload: %s\n", (char *)data);
	} else if (status == RESP_ERROR || status == RESP_NOT_CONNECTED) {
		/* No reply text: a wireviewd from before 0x0B, which does
		 * not know the command. */
		fprintf(stderr, "wireviewctl: this wireviewd cannot reload its settings; restart it:\n"
			"  sudo systemctl restart wireviewd\n");
	} else {
		fprintf(stderr, "wireviewctl: unexpected status %u from wireviewd\n", status);
	}
	free(data);
	return ret;
}

static int cfg_cmd_show(int show_secret)
{
	int fd = open(g_config_path, O_RDONLY | O_CLOEXEC);
	char *text;

	if (fd < 0 && errno == ENOENT) {
		fprintf(stderr, "wireviewctl: %s does not exist: these are the defaults\n",
			g_config_path);
		cfg_show("", show_secret, stdout);
		return 0;
	}
	if (fd < 0 || !(text = cfg_slurp(fd))) {
		int e = errno;

		fprintf(stderr, "wireviewctl: cannot read %s: %s\n", g_config_path, strerror(e));
		if (fd >= 0)
			close(fd);
		if (e == EACCES || e == EPERM)
			cfg_access_hint();
		return 1;
	}
	close(fd);
	cfg_show(text, show_secret, stdout);
	explicit_bzero(text, strlen(text));
	free(text);
	return 0;
}

/* "secret=-": the secret from the first line of stdin, which keeps it out
 * of ps and the shell history. */
static int cfg_secret_stdin(char *out, size_t cap)
{
	char line[CFG_VALMAX + 2];

	if (!fgets(line, sizeof(line), stdin)) {
		fprintf(stderr, "wireviewctl: secret=-: no line on standard input\n");
		return -1;
	}
	size_t n = strcspn(line, "\r\n");
	if (line[n] == '\0' && n == sizeof(line) - 1) {
		fprintf(stderr, "wireviewctl: secret=-: line too long\n");
		explicit_bzero(line, sizeof(line));
		return -1;
	}
	line[n] = '\0';
	snprintf(out, cap, "%s", line);
	explicit_bzero(line, sizeof(line));
	return 0;
}

/* Parse and check "key=value" arguments into vals (CFG_VALMAX each; NULL
 * in set[] for keys not given). Returns 0, or -1 after printing why. */
static int cfg_parse_args(int n, char **args, char vals[CFG_NKEYS][CFG_VALMAX],
			  const char *set[CFG_NKEYS])
{
	for (int k = 0; k < CFG_NKEYS; k++)
		set[k] = NULL;
	if (n == 0) {
		fprintf(stderr, "wireviewctl: config set needs at least one key=value "
			"(keys: remote_enabled, port, bind, secret, log_days)\n");
		return -1;
	}
	for (int i = 0; i < n; i++) {
		char key[64], raw[CFG_VALMAX];
		const char *eq = strchr(args[i], '=');
		const char *v;
		int k;

		if (!eq || (size_t)(eq - args[i]) >= sizeof(key)) {
			fprintf(stderr, "wireviewctl: config set: '%s' is not key=value\n", args[i]);
			return -1;
		}
		snprintf(key, sizeof(key), "%.*s", (int)(eq - args[i]), args[i]);
		k = cfg_key_index(key);
		if (k < 0) {
			fprintf(stderr, "wireviewctl: config set: unknown key '%s' "
				"(keys: remote_enabled, port, bind, secret, log_days)\n", key);
			return -1;
		}
		v = eq + 1;
		if (k == CFG_SECRET && strcmp(v, "-") == 0) {
			if (cfg_secret_stdin(raw, sizeof(raw)) < 0)
				return -1;
			v = raw;
		}
		int bad = cfg_validate(k, v, vals[k]);
		explicit_bzero(raw, sizeof(raw));
		if (bad)
			return -1;
		set[k] = vals[k];
	}
	return 0;
}

static int cfg_cmd_set(int n, char **args)
{
	char vals[CFG_NKEYS][CFG_VALMAX];
	const char *set[CFG_NKEYS];
	int created = 0;

	if (cfg_parse_args(n, args, vals, set) < 0) {
		explicit_bzero(vals, sizeof(vals));
		return 2;
	}

	/* One fd to read and rewrite, so owner and mode stay; the lock keeps
	 * two writers (this tool, the desktop agent) from interleaving. */
	int fd = open(g_config_path, O_RDWR | O_CLOEXEC);
	if (fd < 0 && errno == ENOENT) {
		/* Only root can create it (the directory is not group
		 * writable): give it the packages' mode and group. */
		fd = open(g_config_path, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0660);
		created = fd >= 0;
	}
	if (fd < 0) {
		int e = errno;

		fprintf(stderr, "wireviewctl: cannot write %s: %s\n", g_config_path, strerror(e));
		if (e == EACCES || e == EPERM || e == EROFS)
			cfg_access_hint();
		explicit_bzero(vals, sizeof(vals));
		return 1;
	}
	if (created) {
		struct group *g = getgrnam("wireview");

		if (fchmod(fd, 0660) < 0 || (g && fchown(fd, (uid_t)-1, g->gr_gid) < 0))
			fprintf(stderr, "wireviewctl: warning: %s: could not set mode 0660 "
				"root:wireview: %s\n", g_config_path, strerror(errno));
	}
	while (flock(fd, LOCK_EX) < 0 && errno == EINTR)
		;

	char *text = cfg_slurp(fd);
	char *out = text ? cfg_rewrite(text, set) : NULL;
	explicit_bzero(vals, sizeof(vals));
	if (text) {
		explicit_bzero(text, strlen(text));
		free(text);
	}
	if (!out) {
		fprintf(stderr, "wireviewctl: cannot read %s: %s\n", g_config_path,
			strerror(errno));
		close(fd);
		return 1;
	}

	/* In place: truncate, write, fsync. */
	size_t len = strlen(out), off = 0;
	int ok = lseek(fd, 0, SEEK_SET) == 0 && ftruncate(fd, 0) == 0;
	while (ok && off < len) {
		ssize_t w = write(fd, out + off, len - off);
		if (w < 0 && errno == EINTR)
			continue;
		if (w <= 0)
			ok = 0;
		else
			off += (size_t)w;
	}
	if (ok && fsync(fd) < 0)
		ok = 0;
	int e = errno;
	explicit_bzero(out, len);
	free(out);
	if (close(fd) < 0 && ok) {
		ok = 0;
		e = errno;
	}
	if (!ok) {
		fprintf(stderr, "wireviewctl: writing %s failed: %s\n", g_config_path, strerror(e));
		return 1;
	}
	return cfg_reload(1);
}

static int cmd_config(int argc, char **argv)
{
	const char *sub = NULL;
	int show_secret = 0, first = 0, nargs = 0;

	if (g_host) {
		fprintf(stderr, "wireviewctl: config is local only: it edits this machine's %s.\n"
			"Run it on the host whose daemon you want to change.\n", g_config_path);
		return 1;
	}
	for (int i = 2; i < argc; i++) {
		if (strcmp(argv[i], "--show-secret") == 0) {
			show_secret = 1;
		} else if (!sub) {
			sub = argv[i];
			first = i + 1;
		} else {
			nargs++;
		}
	}
	if (!sub || strcmp(sub, "show") == 0) {
		if (nargs) {
			fprintf(stderr, "wireviewctl: config show takes no arguments\n");
			return 1;
		}
		return cfg_cmd_show(show_secret);
	}
	if (strcmp(sub, "reload") == 0) {
		if (nargs || show_secret) {
			fprintf(stderr, "wireviewctl: config reload takes no arguments\n");
			return 1;
		}
		return cfg_reload(0);
	}
	if (strcmp(sub, "set") == 0) {
		char *args[64];
		int n = 0;

		if (show_secret) {
			fprintf(stderr, "wireviewctl: --show-secret goes with config show\n");
			return 2;
		}
		for (int i = first; i < argc && n < 64; i++)
			if (strcmp(argv[i], "--show-secret") != 0)
				args[n++] = argv[i];
		return cfg_cmd_set(n, args);
	}
	fprintf(stderr, "wireviewctl: unknown config command '%s' (show, set, reload)\n", sub);
	return 1;
}

static void usage(void)
{
	fprintf(stderr,
		"Usage: wireviewctl [--device DEV] [--host H[:port] [--secret-file FILE]]\n"
		"                   [--serial[=PORT]] <command> [args]\n"
		"\n"
		"Global options:\n"
		"  --device DEV      The device to address when several are attached: its\n"
		"                    index, UID or USB serial, or the last digits of either\n"
		"                    (see \"devices\"). Without it, info, build and sensors\n"
		"                    show every device, other reads go to the primary\n"
		"                    (lowest index), and commands that change a device\n"
		"                    refuse to run while more than one is connected.\n"
		"  --host H[:port]   Talk to wireviewd on H over HTTP (default port 9876)\n"
		"                    instead of the local socket: info, build, sensors and\n"
		"                    read-config read; screen, nvm, clear-faults and\n"
		"                    write-config are signed with the shared secret.\n"
		"                    bootloader and flash are local only.\n"
		"  --secret-file FILE  Shared secret for signed writes: the passphrase, or a\n"
		"                    file with a secret= line (like /etc/wireview/config).\n"
		"                    Without it, $WIREVIEW_SECRET is used.\n"
		"  --serial[=PORT]   Read the device over its serial port, with no daemon\n"
		"                    or module: devices, info, build and sensors. Every\n"
		"                    WireView on USB, or the one at PORT\n"
		"                    (/dev/ttyACM0, /dev/serial/by-id/...). The port must\n"
		"                    be free: not held by wireviewd or the WireView app.\n"
		"\n"
		"Commands (require wireviewd running, or --serial where noted):\n"
		"  devices           List the devices wireviewd drives: index (the hwmon device\n"
		"                    wireview, wireview1, ...), state, USB serial, UID, edition,\n"
		"                    firmware, serial port, USB port and hwmon directory\n"
		"                    (--serial: the devices on USB, indexed by port)\n"
		"  info              Show device firmware, UID, build, product and edition\n"
		"                    (every device, or the --device one; also --serial)\n"
		"  clear-faults [STATUS_MASK [LOG_MASK]]\n"
		"                    Clear faults. Masks are hex bits to clear (default FFFF,\n"
		"                    i.e. all active faults and the whole fault log)\n"
		"  read-config       Read device config (hex to stdout)\n"
		"  write-config FILE Write device config (hex from file)\n"
		"  screen CMD        Change display (main|simple|current|temp|status|same|pause|resume)\n"
		"  nvm CMD           NVM operation (load|store|reset|load-cal|store-cal|load-cal-factory|store-cal-factory)\n"
		"  build             Show firmware build string (also --serial)\n"
		"  bootloader        Enter DFU bootloader mode\n"
		"  flash [FILE] [-y] [--force]\n"
		"                    Flash firmware (.hex or .bin) via DFU (needs dfu-util;\n"
		"                    works without the daemon if the bootloader is already up).\n"
		"                    Without FILE, flashes the bundled image at\n"
		"                    " DEFAULT_FIRMWARE_PATH "\n"
		"                    Refuses an image for another product, the build the\n"
		"                    device runs, an older build, and on a Noctua Edition\n"
		"                    a build before 2026-09-02; --force overrides that.\n"
		"                    -y only skips the confirmation prompt.\n"
		"\n"
		"Commands (require wireview_hwmon module, --serial or --host):\n"
		"  sensors [--json | --format FMT] [--watch MS] [--output FILE]\n"
		"                    Show all sensor readings from hwmon sysfs, for every\n"
		"                    device (or the --device one); --json prints the same\n"
		"                    schema as the daemon's GET /sensors.\n"
		"                    --format prints one line per device from FMT, where\n"
		"                    {name} is a reading: a name sensors prints, in V, A,\n"
		"                    W, degC or J instead of mV, mA, uW, m-degC or uJ\n"
		"                    ({total_power_w}, {pin1_current_a}), or energy_wh,\n"
		"                    max_pin_current_a; {name:N} gives N decimals.\n"
		"                    --watch reads again every MS ms until stopped (with\n"
		"                    --serial the port stays open). --output writes to\n"
		"                    FILE instead, replacing it whole each time and\n"
		"                    leaving it empty while there is no reading.\n"
		"\n"
		"Monitor:\n"
		"  top [--host H[:port][,H2...]]... [--interval MS]\n"
		"                    Live dashboard: the local devices plus remote hosts.\n"
		"                    --host repeats and/or takes a comma/space list; hosts are\n"
		"                    also read from /etc/wireview/hosts, and the global\n"
		"                    --host (before \"top\") adds one more. Press q to quit.\n"
		"\n"
		"Daemon settings (" CONFIG_PATH ", local only):\n"
		"  config [show] [--show-secret]\n"
		"                    Print the settings wireviewd uses, as key=value lines\n"
		"                    (remote_enabled, port, bind, secret, log_days, then\n"
		"                    any other keys); the secret is masked unless\n"
		"                    --show-secret is given.\n"
		"  config set KEY=VALUE...\n"
		"                    Change settings and have wireviewd apply them, no\n"
		"                    restart: remote_enabled=0|1 (on/off, true/false),\n"
		"                    port=1024-65535, bind= (all) or a numeric IPv4/IPv6\n"
		"                    address, secret=TEXT (secret=- reads it from stdin,\n"
		"                    out of ps and the shell history), log_days=0-3650.\n"
		"                    Comments and other lines are kept. Needs root or the\n"
		"                    wireview group (log in again after joining it).\n"
		"  config reload     Have wireviewd re-read the file after a manual edit\n"
		"                    (same as systemctl reload wireviewd)\n"
		"\n"
		"Other:\n"
		"  -V, --version     Print the wireviewctl version\n"
	);
}

int main(int argc, char **argv)
{
	/* Global options come before the command; shift them off so the
	 * commands keep seeing their own arguments from argv[2]. */
	int argi = 1;
	while (argi < argc) {
		const char *o = argv[argi];
		if (strcmp(o, "--host") == 0 || strcmp(o, "--secret-file") == 0 ||
		    strcmp(o, "--device") == 0) {
			if (argi + 1 >= argc) {
				fprintf(stderr, "wireviewctl: %s needs an argument\n", o);
				return 1;
			}
			if (o[2] == 'h')
				g_host = argv[argi + 1];
			else if (o[2] == 'd')
				g_device = argv[argi + 1];
			else
				g_secret_file = argv[argi + 1];
			argi += 2;
		} else if (strcmp(o, "--serial") == 0) {
			g_serial = 1;
			argi++;
		} else if (strncmp(o, "--serial=", 9) == 0) {
			g_serial = 1;
			g_serial_port = o + 9;
			argi++;
		} else if (strncmp(o, "--device=", 9) == 0) {
			g_device = o + 9;
			argi++;
		} else if (strncmp(o, "--host=", 7) == 0) {
			g_host = o + 7;
			argi++;
		} else if (strncmp(o, "--secret-file=", 14) == 0) {
			g_secret_file = o + 14;
			argi++;
		} else if (strcmp(o, "--secret") == 0 || strncmp(o, "--secret=", 9) == 0) {
			fprintf(stderr, "wireviewctl: no --secret option: a secret on the command "
				"line is visible in ps.\nUse --secret-file FILE or WIREVIEW_SECRET.\n");
			return 1;
		} else {
			break;
		}
	}
	if (g_host && !g_host[0]) {
		fprintf(stderr, "wireviewctl: --host needs a host name\n");
		return 1;
	}
	if (g_serial_port && !g_serial_port[0]) {
		fprintf(stderr, "wireviewctl: --serial= needs a port, e.g. --serial=/dev/ttyACM0\n");
		return 1;
	}
	if (g_serial && g_host) {
		fprintf(stderr, "wireviewctl: --serial and --host exclude each other\n");
		return 1;
	}
	argv += argi - 1;
	argc -= argi - 1;

	if (argc < 2) {
		usage();
		return 1;
	}

	const char *cmd = argv[1];

	if (g_host && (strcmp(cmd, "bootloader") == 0 || strcmp(cmd, "flash") == 0)) {
		fprintf(stderr, "wireviewctl: %s is local only: wireviewd never exposes the "
			"bootloader over the network.\nRun it on the machine the device is "
			"attached to.\n", cmd);
		return 1;
	}

	if (strcmp(cmd, "--version") == 0 || strcmp(cmd, "-V") == 0) {
		printf("wireviewctl %s\n", WIREVIEW_PKG_VERSION);
		return 0;
	}
	if (g_device && !g_device[0]) {
		fprintf(stderr, "wireviewctl: --device needs a device\n");
		return 1;
	}
	/* --serial reads the device itself; everything else goes through
	 * wireviewd. */
	if (g_serial && strcmp(cmd, "devices") != 0 && strcmp(cmd, "info") != 0 &&
	    strcmp(cmd, "build") != 0 && strcmp(cmd, "sensors") != 0 &&
	    strcmp(cmd, "help") != 0 && strcmp(cmd, "--help") != 0 &&
	    strcmp(cmd, "-h") != 0) {
		fprintf(stderr, "wireviewctl: --serial reads only: devices, info, build "
			"and sensors.\n%s needs wireviewd.\n", cmd);
		return 1;
	}
	/* config talks to the daemon about itself, and help needs nothing.
	 * With --serial, ser_setup() picks the --device one. */
	if (g_device && !g_serial && strcmp(cmd, "config") != 0 && strcmp(cmd, "help") != 0 &&
	    strcmp(cmd, "--help") != 0 && strcmp(cmd, "-h") != 0 &&
	    strcmp(cmd, "devices") != 0 && resolve_device())
		return 1;
	if (strcmp(cmd, "devices") == 0)
		return cmd_devices();
	if (strcmp(cmd, "info") == 0)
		return cmd_info();
	if (strcmp(cmd, "clear-faults") == 0) {
		if (argc > 4) {
			fprintf(stderr, "wireviewctl: clear-faults takes at most STATUS_MASK LOG_MASK\n");
			return 1;
		}
		return cmd_clear_faults(argc > 2 ? argv[2] : NULL,
					argc > 3 ? argv[3] : NULL);
	}
	if (strcmp(cmd, "read-config") == 0)
		return cmd_read_config();
	if (strcmp(cmd, "write-config") == 0) {
		if (argc < 3) {
			fprintf(stderr, "wireviewctl: write-config requires a file path\n");
			return 1;
		}
		return cmd_write_config(argv[2]);
	}
	if (strcmp(cmd, "screen") == 0) {
		if (argc < 3) {
			fprintf(stderr, "wireviewctl: screen requires a command name\n"
				"Valid: main, simple, current, temp, status, same, pause, resume\n");
			return 1;
		}
		return cmd_screen(argv[2]);
	}
	if (strcmp(cmd, "nvm") == 0) {
		if (argc < 3) {
			fprintf(stderr, "wireviewctl: nvm requires a command name\n"
				"Valid: load, store, reset, load-cal, store-cal, "
				"load-cal-factory, store-cal-factory\n");
			return 1;
		}
		return cmd_nvm(argv[2]);
	}
	if (strcmp(cmd, "build") == 0)
		return cmd_build();
	if (strcmp(cmd, "flash") == 0) {
		const char *path = NULL;
		int yes = 0, force = 0;
		for (int i = 2; i < argc; i++) {
			if (strcmp(argv[i], "-y") == 0) {
				yes = 1;
			} else if (strcmp(argv[i], "--force") == 0) {
				force = 1;
			} else if (argv[i][0] == '-' && argv[i][1]) {
				fprintf(stderr, "wireviewctl: flash: unknown option '%s'\n", argv[i]);
				return 1;
			} else if (!path) {
				path = argv[i];
			} else {
				fprintf(stderr, "wireviewctl: flash takes one firmware file at most\n");
				return 1;
			}
		}
		if (!path) {
			if (access(DEFAULT_FIRMWARE_PATH, R_OK) != 0) {
				fprintf(stderr, "wireviewctl: no firmware file given and the bundled image\n"
					"is not installed at %s\n"
					"(install/upgrade the wireview-hwmon package, or pass a file path)\n",
					DEFAULT_FIRMWARE_PATH);
				return 1;
			}
			path = DEFAULT_FIRMWARE_PATH;
			printf("using bundled firmware: %s\n", path);
		}
		return cmd_flash(path, yes, force);
	}
	if (strcmp(cmd, "bootloader") == 0)
		return cmd_bootloader();
	if (strcmp(cmd, "sensors") == 0)
		return cmd_sensors(argc, argv);
	if (strcmp(cmd, "top") == 0)
		return cmd_top(argc, argv);
	if (strcmp(cmd, "config") == 0)
		return cmd_config(argc, argv);
	if (strcmp(cmd, "help") == 0 || strcmp(cmd, "--help") == 0 || strcmp(cmd, "-h") == 0) {
		usage();
		return 0;
	}

	fprintf(stderr, "wireviewctl: unknown command '%s'\n", cmd);
	usage();
	return 1;
}
