/*
 * Unit tests for wireviewctl: the Intel HEX firmware loader, the
 * clear-faults mask parser, the remote /sensors JSON reader, the sysfs
 * reader (against a fake hwmon directory via $WIREVIEW_HWMON_PATH), the
 * "sensors" / "sensors --json" output, the device edition read from a
 * fake wireviewd socket, the flash gates (build dates, the product
 * alias, the verdict, and that a refused flash sends nothing), and the
 * "config" command (show, the in-place rewrite, validation).
 *
 * wireviewctl.c is one file of static functions, so it is compiled into
 * this test directly with its main() renamed out of the way.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
/* The daemon socket is a variable here, so a test can point the CLI at a
 * fake wireviewd; it starts out where no daemon listens. */
#undef SOCK_PATH
static char g_sock_path[108] = "/nonexistent/wireviewd.sock";
#define SOCK_PATH g_sock_path

#define main wireviewctl_main
#include "../wireviewctl.c"
#undef main

#include <ctype.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include "check.h"

#ifndef WV_SRCDIR
#define WV_SRCDIR ".."
#endif

static char g_tmpdir[] = "/tmp/wireview-test-ctl-XXXXXX";

/* Write text to a file in the temp dir; returns its path (static). */
static const char *write_file(const char *name, const void *data, size_t len)
{
	static char path[PATH_MAX];
	FILE *f;

	snprintf(path, sizeof(path), "%s/%s", g_tmpdir, name);
	f = fopen(path, "wb");
	if (!f)
		return NULL;
	fwrite(data, 1, len, f);
	fclose(f);
	return path;
}

/* Run stmt with stdout captured into buf (NUL-terminated). */
#define CAPTURE(buf, stmt) do {						\
	char cpath_[PATH_MAX];						\
	snprintf(cpath_, sizeof(cpath_), "%s/stdout", g_tmpdir);	\
	fflush(stdout);							\
	int saved_out_ = dup(1);					\
	int cfd_ = open(cpath_, O_WRONLY | O_CREAT | O_TRUNC, 0600);	\
	if (cfd_ >= 0) { dup2(cfd_, 1); close(cfd_); }			\
	stmt;								\
	fflush(stdout);							\
	if (saved_out_ >= 0) { dup2(saved_out_, 1); close(saved_out_); } \
	FILE *cf_ = fopen(cpath_, "r");					\
	size_t cn_ = cf_ ? fread((buf), 1, sizeof(buf) - 1, cf_) : 0;	\
	(buf)[cn_] = '\0';						\
	if (cf_) fclose(cf_);						\
} while (0)

/* load_firmware() with stderr captured into err (NUL-terminated). */
static long load_capture(const char *path, uint8_t **img, char *err, size_t cap)
{
	char epath[PATH_MAX];
	uint32_t base;
	int ver;
	long len;

	snprintf(epath, sizeof(epath), "%s/stderr", g_tmpdir);
	fflush(stderr);
	int saved = dup(2);
	int fd = open(epath, O_WRONLY | O_CREAT | O_TRUNC, 0600);
	if (fd >= 0) { dup2(fd, 2); close(fd); }
	len = load_firmware(path, img, &base, &ver, NULL, 0);
	fflush(stderr);
	if (saved >= 0) { dup2(saved, 2); close(saved); }
	FILE *f = fopen(epath, "r");
	size_t n = f ? fread(err, 1, cap - 1, f) : 0;
	err[n] = '\0';
	if (f) fclose(f);
	return len;
}

/* Append one Intel HEX record (with checksum) to buf. */
static void hex_record(char *buf, unsigned addr, unsigned type,
		       const uint8_t *data, unsigned n)
{
	unsigned sum = n + (addr >> 8) + (addr & 0xFF) + type;
	char *p = buf + strlen(buf);

	p += sprintf(p, ":%02X%04X%02X", n, addr & 0xFFFF, type);
	for (unsigned i = 0; i < n; i++) {
		p += sprintf(p, "%02X", data[i]);
		sum += data[i];
	}
	sprintf(p, "%02X\n", (0x100 - (sum & 0xFF)) & 0xFF);
}

/* Encode img (len bytes at base) as Intel HEX with 16-byte data records,
 * emitting a type 04 (extended linear address) record at the start and
 * whenever the upper 16 address bits change. */
static void hex_image(char *buf, uint32_t base, const uint8_t *img, size_t len)
{
	uint32_t upper = 0xFFFFFFFFu;

	buf[0] = '\0';
	for (size_t off = 0; off < len; ) {
		uint32_t a = base + (uint32_t)off;
		unsigned n = 16;

		if ((a >> 16) != upper) {
			uint8_t ela[2] = { (uint8_t)(a >> 24), (uint8_t)(a >> 16) };
			upper = a >> 16;
			hex_record(buf, 0, 4, ela, 2);
		}
		/* never let a record run across a 64 KiB boundary */
		if ((a & 0xFFFF) + n > 0x10000)
			n = 0x10000 - (a & 0xFFFF);
		if (off + n > len)
			n = (unsigned)(len - off);
		hex_record(buf, a & 0xFFFF, 0, img + off, n);
		off += n;
	}
	hex_record(buf, 0, 1, NULL, 0);
}

static void test_load_firmware_handwritten(void)
{
	/* ELA 0x0800, 16 bytes at 0x08000000, ELA 0x0801, one byte at
	 * 0x08010000; the gap is filled with 0xFF. */
	static const char hex[] =
		":020000040800F2\n"
		":10000000000102030405060708090A0B0C0D0E0F78\n"
		":020000040801F1\n"
		":0100000055AA\n"
		":00000001FF\n";
	const char *path = write_file("hand.hex", hex, sizeof(hex) - 1);
	uint8_t *img = NULL;
	uint32_t base = 0;
	int ver = 0;
	char build[40] = "x";

	long len = load_firmware(path, &img, &base, &ver, build, sizeof(build));
	CHECK_EQ_INT(len, 0x10001);
	CHECK_EQ_INT(base, 0x08000000u);
	CHECK(img != NULL);
	if (img && len == 0x10001) {
		for (int i = 0; i < 16; i++)
			CHECK_EQ_INT(img[i], i);
		CHECK_EQ_INT(img[16], 0xFF);
		CHECK_EQ_INT(img[0xFFFF], 0xFF);
		CHECK_EQ_INT(img[0x10000], 0x55);
		/* offsets 194 and 227.. fall in the 0xFF gap */
		CHECK_EQ_INT(ver, 0xFF);
		CHECK_EQ_INT(strlen(build), 32);
	}
	free(img);

	/* The image starts at the first data byte, not at 0x08000000, and
	 * CRLF line ends, blank lines and blanks around a record are fine
	 * (the file itself must start with ':' to be taken as Intel HEX). */
	static const char crlf[] =
		":020000040800F2\r\n"
		"\r\n"
		" \t:02001000ABCD76 \r\n"
		":00000001FF\r\n";
	path = write_file("crlf.hex", crlf, sizeof(crlf) - 1);
	img = NULL;
	len = load_firmware(path, &img, &base, &ver, build, sizeof(build));
	CHECK_EQ_INT(len, 2);
	CHECK_EQ_INT(base, 0x08000010u);
	if (img && len == 2)
		CHECK(img[0] == 0xAB && img[1] == 0xCD);
	/* Too short to hold the version byte or build string. */
	CHECK_EQ_INT(ver, -1);
	CHECK_EQ_STR(build, "");
	free(img);

	/* Type 02 (extended segment address) replaces a type 04 upper
	 * address and vice versa: segment 0x1000 then ELA 0x0800 puts the
	 * data at 0x08000000 again. Lowercase digits are accepted. */
	static const char seg_then_ela[] =
		":020000021000ec\n"
		":020000040800F2\n"
		":0100000011EE\n"
		":00000001FF\n";
	path = write_file("seg-ela.hex", seg_then_ela, sizeof(seg_then_ela) - 1);
	img = NULL;
	len = load_firmware(path, &img, &base, &ver, NULL, 0);
	CHECK_EQ_INT(len, 1);
	CHECK_EQ_INT(base, 0x08000000u);
	if (img && len == 1)
		CHECK_EQ_INT(img[0], 0x11);
	free(img);

	/* Start-address records (03 and 05) are checked and ignored. */
	static const char start[] =
		":020000040800F2\n"
		":0100000011EE\n"
		":040000050800018965\n"
		":0400000300001000E9\n"
		":00000001FF\n";
	path = write_file("start.hex", start, sizeof(start) - 1);
	img = NULL;
	len = load_firmware(path, &img, &base, &ver, NULL, 0);
	CHECK_EQ_INT(len, 1);
	free(img);

	/* Records after the EOF record are ignored, even broken ones. */
	static const char eof[] =
		":020000040800F2\n"
		":0100000011EE\n"
		":00000001FF\n"
		":0100100022CD\n"
		"garbage\n";
	path = write_file("eof.hex", eof, sizeof(eof) - 1);
	img = NULL;
	len = load_firmware(path, &img, &base, &ver, NULL, 0);
	CHECK_EQ_INT(len, 1);
	CHECK_EQ_INT(base, 0x08000000u);
	free(img);

	/* The last byte of the 4 MiB window is still inside it. */
	static const char edge[] =
		":020000040800F2\n"
		":0100000011EE\n"
		":02000004083FB3\n"
		":01FFFF0022DF\n"
		":00000001FF\n";
	path = write_file("edge.hex", edge, sizeof(edge) - 1);
	img = NULL;
	len = load_firmware(path, &img, &base, &ver, NULL, 0);
	CHECK_EQ_INT(len, 4 * 1024 * 1024);
	if (img && len == 4 * 1024 * 1024)
		CHECK(img[0] == 0x11 && img[len - 1] == 0x22 && img[len - 2] == 0xFF);
	free(img);
}

/* The firmware image the packages ship: it must keep loading, with the
 * version byte and build string where cmd_flash() reads them. */
static void test_load_firmware_bundled(void)
{
	uint8_t *img = NULL;
	uint32_t base = 0;
	int ver = -1;
	char build[40] = "";

	long len = load_firmware(WV_SRCDIR "/firmware/TG-WV-PRO2-FW.hex",
				 &img, &base, &ver, build, sizeof(build));
	CHECK(len > 64 * 1024);
	CHECK_EQ_INT(base, 0x08000000u);
	CHECK(ver > 0 && ver < 0xFF);
	CHECK(strlen(build) > 0);
	for (const char *p = build; *p; p++)
		CHECK(*p >= 0x20 && *p < 0x7F);
	if (img && len > 0) {
		/* An STM32 vector table: the initial SP in RAM, the reset
		 * vector in this image (Thumb bit set). */
		uint32_t sp = img[0] | img[1] << 8 | img[2] << 16 | (uint32_t)img[3] << 24;
		uint32_t pc = img[4] | img[5] << 8 | img[6] << 16 | (uint32_t)img[7] << 24;
		CHECK((sp & 0xFF000000u) == 0x20000000u);
		CHECK((pc & 1) && pc - 1 >= base && pc - 1 < base + (uint32_t)len);
	}
	CHECK(strncmp(build, "TG-WV-PRO2-FW_", 14) == 0);
	free(img);

	/* One flipped digit, or the file cut short, and it no longer loads. */
	static char text[512 * 1024];
	FILE *f = fopen(WV_SRCDIR "/firmware/TG-WV-PRO2-FW.hex", "rb");
	size_t n = f ? fread(text, 1, sizeof(text) - 1, f) : 0;
	if (f)
		fclose(f);
	CHECK(n > 0 && n < sizeof(text) - 1);
	text[n] = '\0';
	char *line = text;
	for (int i = 1; i < 100 && line; i++) {
		line = strchr(line, '\n');
		if (line)
			line++;
	}
	CHECK(line && line[0] == ':' && line[9] != '\r');
	if (line && line[0] == ':') {
		char err[512], orig = line[9];
		line[9] = orig == '0' ? '1' : '0';	/* first data digit */
		const char *path = write_file("flipped.hex", text, n);
		img = NULL;
		len = load_capture(path, &img, err, sizeof(err));
		CHECK_EQ_INT(len, -1);
		CHECK(strstr(err, "line 100: bad checksum") != NULL);
		if (len >= 0)
			free(img);

		/* Cut inside record 100 (':' and 20 digits), then right
		 * after it. */
		line[9] = orig;
		path = write_file("cut.hex", text, (size_t)(line - text) + 21);
		img = NULL;
		len = load_capture(path, &img, err, sizeof(err));
		CHECK_EQ_INT(len, -1);
		CHECK(strstr(err, "line 100: record shorter than its byte count") != NULL);
		if (len >= 0)
			free(img);

		path = write_file("cut.hex", text, (size_t)(strchr(line, '\n') + 1 - text));
		img = NULL;
		len = load_capture(path, &img, err, sizeof(err));
		CHECK_EQ_INT(len, -1);
		CHECK(strstr(err, "no end-of-file record after line 100") != NULL);
		if (len >= 0)
			free(img);
	}
}

static void test_load_firmware_buildstruct(void)
{
	/* A 300-byte image straddling a 64 KiB boundary, so the file needs
	 * two ELA records; BuildStruct version at +194, build at +227. */
	enum { LEN = 300 };
	const uint32_t base = 0x0800FF80u;
	uint8_t img_in[LEN];
	static char hex[8192];

	for (int i = 0; i < LEN; i++)
		img_in[i] = (uint8_t)(i ^ 0x5A);
	img_in[194] = 7;
	memset(img_in + 227, 0, 33);
	memcpy(img_in + 227, "WV2 2025-06-01 build 42", 23);
	hex_image(hex, base, img_in, LEN);

	CHECK(strstr(hex, ":020000040800F2") != NULL);
	CHECK(strstr(hex, ":020000040801F1") != NULL);

	const char *path = write_file("build.hex", hex, strlen(hex));
	uint8_t *img = NULL;
	uint32_t got_base = 0;
	int ver = -1;
	char build[40];

	long len = load_firmware(path, &img, &got_base, &ver, build, sizeof(build));
	CHECK_EQ_INT(len, LEN);
	CHECK_EQ_INT(got_base, base);
	if (img && len == LEN)
		CHECK_EQ_MEM(img, img_in, LEN);
	CHECK_EQ_INT(ver, 7);
	CHECK_EQ_STR(build, "WV2 2025-06-01 build 42");
	free(img);

	/* A build string that fills all 32 bytes is cut at 32. */
	memset(img_in + 227, 'B', 32);
	hex_image(hex, base, img_in, LEN);
	path = write_file("build32.hex", hex, strlen(hex));
	img = NULL;
	len = load_firmware(path, &img, &got_base, &ver, build, sizeof(build));
	CHECK_EQ_INT(len, LEN);
	CHECK_EQ_INT(strlen(build), 32);
	free(img);

	/* ... and to the caller's buffer. */
	char small[8];
	img = NULL;
	len = load_firmware(path, &img, &got_base, &ver, small, sizeof(small));
	CHECK_EQ_STR(small, "BBBBBBB");
	free(img);

	/* The same image as a raw .bin loads at the default base. */
	img_in[0] = 0x20;	/* anything but ':' */
	path = write_file("fw.bin", img_in, LEN);
	img = NULL;
	len = load_firmware(path, &img, &got_base, &ver, build, sizeof(build));
	CHECK_EQ_INT(len, LEN);
	CHECK_EQ_INT(got_base, 0x08000000u);
	CHECK_EQ_INT(ver, 7);
	if (img && len == LEN)
		CHECK_EQ_MEM(img, img_in, LEN);
	free(img);
}

static void test_load_firmware_errors(void)
{
	uint8_t *img = NULL;
	uint32_t base;
	int ver;
	long len;
	const char *path;

	/* Each file fails, and the message on stderr names the file line.
	 * ELA is the usual first record, putting data at 0x08000000. */
#define ELA ":020000040800F2\n"
#define EOR ":00000001FF\n"
	static char toolong[800];
	snprintf(toolong, sizeof(toolong), ELA ":10000000%0700d\n" EOR, 0);
	static const struct { const char *name, *text, *want; } bad[] = {
		{ "checksum", ELA ":0100000011EF\n" EOR, "line 2: bad checksum" },
		{ "checksum-data", ELA ":10000000000102030405060708090A0B0C0D0E1F78\n" EOR,
		  "line 2: bad checksum" },
		{ "truncated", ELA ":0200000011EE\n" EOR,
		  "line 2: record shorter than its byte count" },
		{ "cut-mid-record", ELA ":10000000000102030405",
		  "line 2: record shorter than its byte count" },
		{ "missing-eof", ELA ":0100000011EE\n",
		  "no end-of-file record after line 2" },
		{ "bad-digit", ELA ":01000000G1EE\n" EOR, "line 2: invalid hex digit" },
		{ "bad-digit-space", ELA ":01000000 11EE\n" EOR, "line 2: invalid hex digit" },
		{ "odd-digits", ELA ":0100000011E\n" EOR, "line 2: odd number of hex digits" },
		{ "too-short", ELA ":00000001\n" EOR, "line 2: record too short" },
		{ "colon-only", ELA ":\n" EOR, "line 2: record too short" },
		{ "extra-bytes", ELA ":0100000011AAEE\n" EOR,
		  "line 2: record longer than its byte count" },
		{ "line-too-long", toolong, "line 2: line too long" },
		{ "not-a-record", ELA "hello\n" EOR, "line 2: not an Intel HEX record" },
		{ "unknown-type", ELA ":00000006FA\n" EOR, "line 2: unknown record type" },
		{ "eof-with-data", ELA ":0100000011EE\n:01000001FFFF\n",
		  "line 3: end-of-file record carries data" },
		{ "ela-length", ":0100000408F3\n:0100000011EE\n" EOR,
		  "line 1: address record must carry 2 bytes" },
		{ "esa-length", ELA ":0100000210ED\n:0100000011EE\n" EOR,
		  "line 2: address record must carry 2 bytes" },
		{ "start-length", ELA ":0100000011EE\n:020000050800F1\n" EOR,
		  "line 3: start-address record must carry 4 bytes" },
		{ "segment-wrap", ELA ":02FFFF001122CD\n" EOR,
		  "line 2: data record runs past its 64 KiB segment" },
		/* no ELA: address 0 */
		{ "below-window", ":0100000011EE\n" EOR, "line 1: data outside the flash window" },
		/* 0x09000000, past the 4 MiB window */
		{ "above-window", ELA ":0100000011EE\n:020000040900F1\n:0100000022DD\n" EOR,
		  "line 4: data outside the flash window" },
		{ "window-end", ":020000040840B2\n:0100000011EE\n" EOR,
		  "line 2: data outside the flash window" },
		/* type 02 replaces the ELA: segment 0 puts this at 0x10 */
		{ "esa-outside", ELA ":0100000011EE\n:020000020000FC\n:0100100022CD\n" EOR,
		  "line 4: data outside the flash window" },
		{ "duplicate", ELA ":0100000011EE\n:0100000022DD\n" EOR,
		  "line 3: data overlaps an earlier record" },
		{ "overlap", ELA ":020000001122CB\n:0100010033CB\n" EOR,
		  "line 3: data overlaps an earlier record" },
		{ "no-data", EOR, "no data records" },
		{ "no-data-ela", ELA ":00000000" "00\n" EOR, "no data records" },
	};
#undef ELA
#undef EOR
	char err[512];
	for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
		char name[64];
		snprintf(name, sizeof(name), "bad-%s.hex", bad[i].name);
		path = write_file(name, bad[i].text, strlen(bad[i].text));
		img = NULL;
		len = load_capture(path, &img, err, sizeof(err));
		if (len != -1 || !strstr(err, bad[i].want) || !strstr(err, name))
			fprintf(stderr, "  case %s: len %ld, stderr \"%s\"\n",
				bad[i].name, len, err);
		CHECK_EQ_INT(len, -1);
		CHECK(strstr(err, bad[i].want) != NULL);
		CHECK(strstr(err, name) != NULL);
		if (len >= 0) { free(img); img = NULL; }
	}

	/* flash fails on a corrupted image before it prints the image line,
	 * looks for dfu-util or talks to the daemon or the bootloader. */
	static char out[1024];
	int rc = -1;
	path = write_file("bad-flash.hex", bad[0].text, strlen(bad[0].text));
	QUIET(CAPTURE(out, rc = cmd_flash(path, 1, 0)));
	CHECK_EQ_INT(rc, 1);
	CHECK_EQ_STR(out, "");

	/* Empty .bin and a missing file. */
	path = write_file("empty.bin", "", 0);
	QUIET(len = load_firmware(path, &img, &base, &ver, NULL, 0));
	CHECK_EQ_INT(len, -1);
	if (len >= 0) { free(img); img = NULL; }
	QUIET(len = load_firmware("/nonexistent/fw.hex", &img, &base, &ver, NULL, 0));
	CHECK_EQ_INT(len, -1);
	if (len >= 0) { free(img); img = NULL; }
}

/* sha256.c's constant-time compare (the daemon checks X-Auth-Sig with it). */
static void test_ct_str_equal(void)
{
	static char a[1024], b[1024];

	CHECK(ct_str_equal("", ""));
	CHECK(ct_str_equal("abc", "abc"));
	CHECK(!ct_str_equal("abc", "abd"));
	CHECK(!ct_str_equal("abc", "xbc"));
	CHECK(!ct_str_equal("DEADBEEF", "deadbeef"));

	/* Equal 64-digit signatures, and one digit off at each end. */
	memset(a, 'f', 64);
	a[64] = '\0';
	memcpy(b, a, 65);
	CHECK(ct_str_equal(a, b));
	b[0] = 'e';
	CHECK(!ct_str_equal(a, b));
	b[0] = 'f';
	b[63] = 'e';
	CHECK(!ct_str_equal(a, b));

	/* One string a prefix of the other, lengths 1, 255, 256 and 512
	 * apart (256 and 512 used to wrap the one-byte length check to 0). */
	static const size_t base[] = { 0, 1, 64 };
	static const size_t delta[] = { 1, 255, 256, 512 };
	for (size_t i = 0; i < sizeof(base) / sizeof(base[0]); i++) {
		for (size_t j = 0; j < sizeof(delta) / sizeof(delta[0]); j++) {
			size_t la = base[i], lb = base[i] + delta[j];
			memset(a, 'a', la);
			a[la] = '\0';
			memset(b, 'a', lb);
			b[lb] = '\0';
			CHECK(!ct_str_equal(a, b));
			CHECK(!ct_str_equal(b, a));
			CHECK(ct_str_equal(b, b));
		}
	}
}

static void test_parse_fault_mask(void)
{
	uint16_t m;
	int rc;

	m = 1;
	CHECK_EQ_INT(parse_fault_mask("FFFF", &m), 0);
	CHECK_EQ_INT(m, 0xFFFF);
	CHECK_EQ_INT(parse_fault_mask("ffff", &m), 0);
	CHECK_EQ_INT(m, 0xFFFF);
	CHECK_EQ_INT(parse_fault_mask("0x1F", &m), 0);
	CHECK_EQ_INT(m, 0x1F);
	CHECK_EQ_INT(parse_fault_mask("0X8000", &m), 0);
	CHECK_EQ_INT(m, 0x8000);
	CHECK_EQ_INT(parse_fault_mask("0", &m), 0);
	CHECK_EQ_INT(m, 0);
	CHECK_EQ_INT(parse_fault_mask("10", &m), 0);
	CHECK_EQ_INT(m, 0x10);	/* hex, not decimal */

	/* Invalid input fails and leaves *out unchanged. */
	static const char *const bad[] = {
		"", "xyz", "12g", "0x", "FFFF ", "10000", "0x10000", "-1",
		"FFFFFFFFFFFFFFFFFFFF",
	};
	for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
		m = 0x1234;
		QUIET(rc = parse_fault_mask(bad[i], &m));
		CHECK_EQ_INT(rc, -1);
		CHECK_EQ_INT(m, 0x1234);
	}
}

static void test_parse_remote(void)
{
	/* Two devices: the first as wireviewd publishes it (disconnected
	 * externals read 0.0), the second as the desktop app does (-100.0
	 * sentinel, no name, no fan key). */
	static const char body[] =
		"{\"host\":\"rig\",\"appVersion\":\"wireviewd\",\"devices\":["
		"{\"id\":\"0102030405060708090A0B0C\",\"name\":\"WireView Pro II\","
		"\"connected\":true,\"hwRev\":\"\",\"fwVer\":\"7\","
		"\"buildString\":\"FAKE build\",\"timestamp\":\"2026-01-01T00:00:00Z\","
		"\"pinVoltage\":[12.000,12.050,11.990,12.010,12.020,12.030],"
		"\"pinCurrent\":[8.000,8.100,7.900,8.050,0.000,8.200],"
		"\"tempInC\":35.5,\"tempOutC\":40.0,\"ext1C\":0.0,\"ext2C\":0.0,"
		"\"psuCapW\":600,\"fan\":42,\"faultStatus\":3,\"faultLog\":256,"
		"\"sumCurrentA\":40.250,\"sumPowerW\":483.100},"
		"{\"id\":\"AA\",\"fwVer\":\"9\","
		"\"pinVoltage\":[1, 2, 3, 4, 5, 6],"
		"\"pinCurrent\":[0.5,0.5,0.5,0.5,0.5,0.5],"
		"\"tempInC\":20.0,\"tempOutC\":21.0,\"ext1C\":-100.0,\"ext2C\":25.5,"
		"\"psuCapW\":300,\"faultStatus\":0,\"faultLog\":0,"
		"\"sumCurrentA\":3.0,\"sumPowerW\":10.5}"
		"]}";
	struct wv_snap s[4];

	memset(s, 0xAB, sizeof(s));
	int n = parse_remote("rig:9876", body, s, 4);
	CHECK_EQ_INT(n, 2);

	/* Strings, and readings converted to sysfs units (mV, mA, uW, m°C). */
	CHECK_EQ_STR(s[0].source, "rig:9876");
	CHECK_EQ_STR(s[0].name, "WireView Pro II");
	CHECK_EQ_STR(s[0].fw, "7");
	CHECK_EQ_STR(s[0].uid, "0102030405060708090A0B0C");
	CHECK_EQ_STR(s[0].build, "FAKE build");
	CHECK(s[0].ok == 1);
	static const long long mv0[6] = { 12000, 12050, 11990, 12010, 12020, 12030 };
	static const long long ma0[6] = { 8000, 8100, 7900, 8050, 0, 8200 };
	/* Per-pin power is V * A, rounded to the nearest uW. */
	static const long long uw0[6] = {
		96000000, 97605000, 94721000, 96680500, 0, 98646000
	};
	for (int i = 0; i < 6; i++) {
		CHECK_EQ_INT(s[0].in_mv[i], mv0[i]);
		CHECK_EQ_INT(s[0].curr_ma[i], ma0[i]);
		CHECK_EQ_INT(s[0].power_uw[i + 1], uw0[i]);
	}
	CHECK_EQ_INT(s[0].curr_ma[6], 40250);		/* sumCurrentA */
	CHECK_EQ_INT(s[0].power_uw[0], 483100000);	/* sumPowerW */
	/* No average / vdd over the network; every current and power. */
	CHECK_EQ_INT(s[0].have_in, 0x3F);
	CHECK_EQ_INT(s[0].have_curr, 0x7F);
	CHECK_EQ_INT(s[0].have_power, 0x7F);
	/* Disconnected externals (0.0 from wireviewd) are absent. */
	CHECK_EQ_INT(s[0].temp_mc[0], 35500);
	CHECK_EQ_INT(s[0].temp_mc[1], 40000);
	CHECK_EQ_INT(s[0].have_temp, 0x3);
	CHECK_EQ_INT(s[0].psu_cap_w, 600);
	CHECK_EQ_INT(s[0].fan, 42);
	CHECK_EQ_INT(s[0].fault_status, 3);
	CHECK_EQ_INT(s[0].fault_log, 256);
	CHECK(s[0].have_fault_status && s[0].have_fault_log);
	CHECK_EQ_INT(s[0].have_energy, 0);		/* no energyJ key */
	CHECK_EQ_INT(s[0].energy_uj, 0);
	for (int i = 0; i < WV_NALARM; i++)
		CHECK_EQ_INT(s[0].alarm[i], -1);	/* /sensors has none */

	CHECK_EQ_STR(s[1].source, "rig:9876");
	CHECK_EQ_STR(s[1].name, "WireView Pro II");	/* default when absent */
	CHECK_EQ_STR(s[1].fw, "9");
	CHECK_EQ_STR(s[1].uid, "AA");
	CHECK_EQ_STR(s[1].build, "");
	CHECK(s[1].ok == 1);			/* no "connected" key */
	CHECK_EQ_INT(s[1].in_mv[0], 1000);
	CHECK_EQ_INT(s[1].in_mv[5], 6000);
	CHECK_EQ_INT(s[1].curr_ma[3], 500);
	CHECK_EQ_INT(s[1].power_uw[6], 3000000);	/* 6 V * 0.5 A */
	/* ext1 is the app's -100 sentinel (absent), ext2 is present. */
	CHECK_EQ_INT(s[1].have_temp, 0xB);
	CHECK_EQ_INT(s[1].temp_mc[3], 25500);
	CHECK_EQ_INT(s[1].fan, -1);		/* no fan key */
	CHECK_EQ_INT(s[1].psu_cap_w, 300);
	/* Values from the first object do not leak into the second. */
	CHECK_EQ_INT(s[1].fault_status, 0);
	CHECK_EQ_INT(s[1].power_uw[0], 10500000);
	CHECK_EQ_INT(s[1].have_energy, 0);

	/* A newer wireviewd adds energyJ; a disconnected device, negative
	 * external temperatures and escaped strings. */
	static const char body3[] =
		"{\"host\":\"h\",\"appVersion\":\"wireviewd\",\"devices\":["
		"{\"id\":\"BB\",\"name\":\"say \\\"hi\\\" C:\\\\x\",\"connected\":false,"
		"\"fwVer\":\"8\",\"buildString\":\"\","
		"\"pinVoltage\":[12.000,0,0,0,0,0],\"pinCurrent\":[-0.001,0,0,0,0,0],"
		"\"tempInC\":-5.5,\"tempOutC\":0.0,\"ext1C\":-40.0,\"ext2C\":-100.0,"
		"\"psuCapW\":0,\"fan\":0,\"faultStatus\":65535,\"faultLog\":1,"
		"\"sumCurrentA\":0.0,\"sumPowerW\":0.0,\"energyJ\":12345.678}]}";
	memset(s, 0xAB, sizeof(s));
	CHECK_EQ_INT(parse_remote("h:1", body3, s, 4), 1);
	CHECK_EQ_STR(s[0].name, "say \"hi\" C:\\x");
	CHECK(s[0].ok == 0);
	CHECK_EQ_INT(s[0].have_energy, 1);
	CHECK_EQ_INT(s[0].energy_uj, 12345678000LL);	/* past 32 bits */
	CHECK_EQ_INT(s[0].curr_ma[0], -1);		/* rounds away from 0 */
	CHECK_EQ_INT(s[0].power_uw[1], -12000);
	/* Onboard sensors are always present, even at 0.0. */
	CHECK_EQ_INT(s[0].temp_mc[0], -5500);
	CHECK_EQ_INT(s[0].temp_mc[1], 0);
	CHECK_EQ_INT(s[0].temp_mc[2], -40000);	/* -40.0 is a valid reading */
	CHECK_EQ_INT(s[0].have_temp, 0x7);
	CHECK_EQ_INT(s[0].psu_cap_w, 0);
	CHECK_EQ_INT(s[0].fan, 0);
	CHECK_EQ_INT(s[0].fault_status, 0xFFFF);

	/* A disconnected onboard sensor reads -100.0 like an external one. */
	static const char body4[] =
		"{\"devices\":[{\"id\":\"CC\",\"tempInC\":-100.0,\"tempOutC\":31.5,"
		"\"ext1C\":-100.0,\"ext2C\":0.5}]}";
	memset(s, 0xAB, sizeof(s));
	CHECK_EQ_INT(parse_remote("h:1", body4, s, 4), 1);
	CHECK_EQ_INT(s[0].have_temp, 0xA);
	CHECK_EQ_INT(s[0].temp_mc[1], 31500);
	CHECK_EQ_INT(s[0].temp_mc[3], 500);

	/* max caps the number of devices written. */
	memset(s, 0, sizeof(s));
	CHECK_EQ_INT(parse_remote("h", body, s, 1), 1);
	CHECK_EQ_STR(s[1].source, "");

	/* No device (daemon without a frame yet), or not /sensors at all. */
	CHECK_EQ_INT(parse_remote("h", "{\"host\":\"x\",\"appVersion\":\"wireviewd\","
				  "\"devices\":[]}", s, 4), 0);
	CHECK_EQ_INT(parse_remote("h", "<html>404</html>", s, 4), 0);
	CHECK_EQ_INT(parse_remote("h", "", s, 4), 0);

	/* A truncated body stops at the last complete object. */
	char cut[sizeof(body)];
	const char *second = strstr(body, "{\"id\":\"AA\"");
	size_t keep = (size_t)(second - body) + 20;
	memcpy(cut, body, keep);
	cut[keep] = '\0';
	CHECK_EQ_INT(parse_remote("h", cut, s, 4), 1);
}

/* A body built to fool a reader that splits objects at the first '}' or
 * matches keys anywhere: braces, brackets, quotes, backslashes and key-like
 * text inside strings, nested objects and arrays holding the same keys,
 * unknown members, non-object array elements and a "devices" key nested
 * in another root member before the real one. Pretty-printed, too. */
static const char tricky_body[] =
	"{ \"note\" : \"not \\\"devices\\\":[{\\\"id\\\":\\\"X\\\"}] here\",\n"
	"  \"meta\": {\"devices\": [{\"id\": \"NESTED\"}], \"n\": [1, {\"}\": \"]\"}]},\n"
	"  \"host\": \"r{i}g\",\n"
	"  \"devices\" : [\n"
	"    {\n"
	"      \"extra\": {\"fan\": 7, \"tempInC\": 99.0, \"name\": \"inner\", \"deep\": {\"a\": [[]]}},\n"
	"      \"list\": [{\"id\": \"x\"}, [1, 2], \"}]\", null, true],\n"
	"      \"id\": \"C0FFEE\",\n"
	"      \"name\": \"a}{b] \\\"q\\\" \\\\ [c\",\n"
	"      \"connected\": true,\n"
	"      \"fwVer\": \"8\",\n"
	"      \"buildString\": \"x\\\"psuCapW\\\":1234,\\\"connected\\\":false,\\\"fan\\\":99}\",\n"
	"      \"pinVoltage\": [ 12.0 , 12.1,12.2 ,12.3, 12.4, 12.5 ],\n"
	"      \"pinCurrent\": [1, 2, 3, 4, 5, 6],\n"
	"      \"tempInC\": 30.5, \"tempOutC\": 31.5, \"ext1C\": 20.0, \"ext2C\": 0.0,\n"
	"      \"psuCapW\": 450, \"fan\": 55, \"faultStatus\": 2, \"faultLog\": 4,\n"
	"      \"sumCurrentA\": 21.0, \"sumPowerW\": 256.0, \"energyJ\": 1.5,\n"
	"      \"unknown\": {\"energyJ\": 999}\n"
	"    },\n"
	"    null, 42, \"{\\\"id\\\":\\\"S\\\"}\", [ {\"id\": \"IN-ARRAY\"} ],\n"
	"    {\"id\": \"D2\", \"name\": \"esc \\/ \\n\\t\\u0041\\u00e9\\u005c\", \"fan\": null,\n"
	"     \"connected\": false, \"note\": \"{\\\"fan\\\":1}\"}\n"
	"  ],\n"
	"  \"trailer\": {\"devices\": []}\n"
	"}\n";

static void test_parse_remote_tricky(void)
{
	struct wv_snap s[4];

	memset(s, 0xAB, sizeof(s));
	CHECK_EQ_INT(parse_remote("rig", tricky_body, s, 4), 2);

	CHECK_EQ_STR(s[0].uid, "C0FFEE");
	CHECK_EQ_STR(s[0].name, "a}{b] \"q\" \\ [c");
	CHECK_EQ_STR(s[0].fw, "8");
	CHECK_EQ_STR(s[0].build, "x\"psuCapW\":1234,\"connected\":false,\"fan\":99}");
	CHECK(s[0].ok == 1);
	CHECK_EQ_INT(s[0].in_mv[0], 12000);
	CHECK_EQ_INT(s[0].in_mv[2], 12200);
	CHECK_EQ_INT(s[0].in_mv[5], 12500);
	CHECK_EQ_INT(s[0].curr_ma[5], 6000);
	CHECK_EQ_INT(s[0].curr_ma[6], 21000);
	CHECK_EQ_INT(s[0].power_uw[0], 256000000);
	/* The device's own keys, not the nested "extra" object's. */
	CHECK_EQ_INT(s[0].temp_mc[0], 30500);
	CHECK_EQ_INT(s[0].temp_mc[1], 31500);
	CHECK_EQ_INT(s[0].temp_mc[2], 20000);
	CHECK_EQ_INT(s[0].have_temp, 0x7);
	CHECK_EQ_INT(s[0].fan, 55);
	CHECK_EQ_INT(s[0].psu_cap_w, 450);
	CHECK_EQ_INT(s[0].fault_status, 2);
	CHECK_EQ_INT(s[0].fault_log, 4);
	CHECK_EQ_INT(s[0].have_energy, 1);
	CHECK_EQ_INT(s[0].energy_uj, 1500000);

	/* null, 42, a string and an array are skipped, not devices. */
	CHECK_EQ_STR(s[1].uid, "D2");
	CHECK_EQ_STR(s[1].name, "esc / \n\tA?\\");
	CHECK(s[1].ok == 0);
	CHECK_EQ_INT(s[1].fan, -1);		/* null is not a number */
	CHECK_EQ_INT(s[1].have_energy, 0);
	CHECK_EQ_STR(s[1].build, "");
	CHECK_EQ_INT((unsigned char)s[2].source[0], 0xAB);	/* untouched past n */

	/* Root members are found the same way, only at the top level. */
	char host[16];
	CHECK_EQ_INT(js_str(tricky_body, "host", host, sizeof(host)), 1);
	CHECK_EQ_STR(host, "r{i}g");
	CHECK(js_member(tricky_body, "fan") == NULL);
	CHECK(js_member(tricky_body, "id") == NULL);
	double d = -1;
	CHECK_EQ_INT(js_num(tricky_body, "host", &d), 0);	/* a string */
	CHECK_EQ_INT(d, -1);

	/* GET /config: "version" is the root member, not text in "data". */
	static const char cfg[] =
		"{\"deviceId\":\"\\\"version\\\":9\",\"data\":\"AAEC\",\"version\":2}";
	CHECK_EQ_INT(js_num(cfg, "version", &d), 1);
	CHECK_EQ_INT(d, 2);
	char b64[16];
	CHECK_EQ_INT(js_str(cfg, "data", b64, sizeof(b64)), 1);
	CHECK_EQ_STR(b64, "AAEC");

	/* Strings are cut to the buffer, escapes never split. */
	char small[5];
	js_str(tricky_body + strlen("{ \"note\" : "), "x", small, sizeof(small));
	CHECK_EQ_STR(small, "");			/* not an object */
	CHECK_EQ_INT(js_str(tricky_body, "note", small, sizeof(small)), 1);
	CHECK_EQ_STR(small, "not ");

	/* Not a /sensors document, or "devices" not an array. */
	CHECK_EQ_INT(parse_remote("h", "[{\"devices\":[{}]}]", s, 4), 0);
	CHECK_EQ_INT(parse_remote("h", "{\"devices\":{\"id\":\"x\"}}", s, 4), 0);
	CHECK_EQ_INT(parse_remote("h", "{\"x\":\"\\\"devices\\\":[{}]\"}", s, 4), 0);
	CHECK_EQ_INT(parse_remote("h", "{\"devices\":[{}]}", s, 4), 1);
	CHECK_EQ_STR(s[0].name, "WireView Pro II");

	/* Every prefix of the body, each in a buffer of exactly its size so
	 * ASan catches any read past the NUL: no crash, and the count only
	 * grows once an object is complete. */
	size_t full = strlen(tricky_body);
	size_t first_end = (size_t)(strstr(tricky_body, "    },\n") - tricky_body) + 5;
	size_t second_end = (size_t)(strstr(tricky_body, "\"{\\\"fan\\\":1}\"}") - tricky_body) + 14;
	int prev = 0, bad_order = 0, bad_count = 0;
	for (size_t len = 0; len <= full; len++) {
		char *buf = malloc(len + 1);
		if (!buf)
			break;
		memcpy(buf, tricky_body, len);
		buf[len] = '\0';
		int n = parse_remote("h", buf, s, 4);
		int want = len >= second_end ? 2 : len >= first_end ? 1 : 0;
		if (n < prev)
			bad_order++;
		if (n != want) {
			if (!bad_count)
				fprintf(stderr, "  prefix %zu: %d devices, want %d\n", len, n, want);
			bad_count++;
		}
		prev = n;
		/* The root and /config readers on the same prefix. */
		js_str(buf, "host", host, sizeof(host));
		js_num(buf, "version", &d);
		js_arr6(buf, "pinVoltage", (double[6]){0});
		free(buf);
	}
	CHECK_EQ_INT(bad_order, 0);
	CHECK_EQ_INT(bad_count, 0);

	/* The old reader's failure: it cut the device at the '}' in its
	 * first string and lost every key after it. */
	static const char brace[] =
		"{\"devices\":[{\"name\":\"}\",\"fan\":3,\"tempInC\":1.5}]}";
	CHECK_EQ_INT(parse_remote("h", brace, s, 4), 1);
	CHECK_EQ_STR(s[0].name, "}");
	CHECK_EQ_INT(s[0].fan, 3);
	CHECK_EQ_INT(s[0].temp_mc[0], 1500);
}

/* What /sensors does not carry is left out of "sensors" and shown as "--"
 * by top, never printed as a 0 reading. */
static void test_remote_absent_fields(void)
{
	static char out[8192];
	struct wv_snap s;

	/* The daemon's full document: pins, sums, temperatures, fan, cap,
	 * faults and energy, but never average/Vdd voltage or alarms. */
	static const char full[] =
		"{\"host\":\"rig\",\"appVersion\":\"wireviewd\",\"devices\":[{"
		"\"id\":\"0102\",\"name\":\"WireView Pro II\",\"connected\":true,"
		"\"hwRev\":\"\",\"fwVer\":\"7\",\"buildString\":\"b\",\"timestamp\":\"t\","
		"\"pinVoltage\":[12.000,12.050,11.990,12.010,12.020,12.030],"
		"\"pinCurrent\":[8.000,8.100,7.900,8.050,0.000,8.200],"
		"\"tempInC\":35.5,\"tempOutC\":0.0,\"ext1C\":0.0,\"ext2C\":-100.0,"
		"\"psuCapW\":0,\"fan\":42,\"faultStatus\":0,\"faultLog\":0,"
		"\"sumCurrentA\":40.250,\"sumPowerW\":483.100,\"energyJ\":1.0}]}";
	CHECK_EQ_INT(parse_remote("rig", full, &s, 1), 1);
	CHECK_EQ_INT(s.have_in, 0x3F);
	CHECK_EQ_INT(s.have_curr, 0x7F);
	CHECK_EQ_INT(s.have_power, 0x7F);
	CAPTURE(out, print_sensors_plain(stdout, &s));
	CHECK(strstr(out, "pin6_voltage_mv: 12030\n") != NULL);
	CHECK(strstr(out, "avg_voltage_mv") == NULL);
	CHECK(strstr(out, "vdd_mv") == NULL);
	CHECK(strstr(out, "alarm_") == NULL);
	CHECK(strstr(out, "temp_onboard_out_mc: 0\n") != NULL);	/* 0.0 onboard is a reading */
	CHECK(strstr(out, "temp_external") == NULL);
	CHECK(strstr(out, "psu_cap: unknown\n") != NULL);	/* 0 = device says unknown */
	CHECK(strstr(out, "fault_status: 0\n") != NULL);
	CHECK(strstr(out, "energy_uj: 1000000\n") != NULL);

	/* A document with none of the readings (another publisher, or a
	 * future schema): no reading lines at all, not a column of zeros. */
	static const char bare[] = "{\"devices\":[{\"id\":\"AA\",\"fwVer\":\"9\"}]}";
	memset(&s, 0xAB, sizeof(s));
	CHECK_EQ_INT(parse_remote("h", bare, &s, 1), 1);
	CHECK(!s.have_in && !s.have_curr && !s.have_power && !s.have_temp);
	CHECK(!s.have_fault_status && !s.have_fault_log && !s.have_energy);
	CHECK_EQ_INT(s.fan, -1);
	CHECK_EQ_INT(s.psu_cap_w, -1);
	CAPTURE(out, print_sensors_plain(stdout, &s));
	CHECK_EQ_STR(out, "");
	CAPTURE(out, draw_panel(&s));
	CHECK(strstr(out, "-- W") != NULL);
	CHECK(strstr(out, "-- A") != NULL);
	CHECK(strstr(out, "Faults --") != NULL);
	CHECK(strstr(out, "Faults none") == NULL);
	CHECK(strstr(out, "0.00") == NULL);
	CHECK(strstr(out, "Fan --") != NULL);
	CHECK(strstr(out, "cap ") == NULL);

	/* Partial arrays, one sum, one fault mask and null values: each
	 * reading on its own. */
	static const char part[] =
		"{\"devices\":[{\"pinVoltage\":[12.0,12.1,12.2],\"pinCurrent\":[1,2],"
		"\"sumPowerW\":10.0,\"sumCurrentA\":null,\"faultLog\":5,\"faultStatus\":\"x\","
		"\"tempInC\":null,\"tempOutC\":30.0,\"psuCapW\":600}]}";
	CHECK_EQ_INT(parse_remote("h", part, &s, 1), 1);
	CHECK_EQ_INT(s.have_in, 0x7);
	CHECK_EQ_INT(s.have_curr, 0x3);
	CHECK_EQ_INT(s.have_power, 0x7);	/* total, pins 1-2 */
	CHECK_EQ_INT(s.have_temp, 0x2);
	CHECK(!s.have_fault_status && s.have_fault_log);
	CAPTURE(out, print_sensors_plain(stdout, &s));
	CHECK(strstr(out, "pin3_voltage_mv: 12200\n") != NULL);
	CHECK(strstr(out, "pin4_voltage_mv") == NULL);
	CHECK(strstr(out, "pin3_current_ma") == NULL);
	CHECK(strstr(out, "total_current_ma") == NULL);
	CHECK(strstr(out, "total_power_uw: 10000000\n") != NULL);
	CHECK(strstr(out, "pin2_power_uw: 24200000\n") != NULL);
	CHECK(strstr(out, "pin3_power_uw") == NULL);
	CHECK(strstr(out, "temp_onboard_in_mc") == NULL);
	CHECK(strstr(out, "temp_onboard_out_mc: 30000\n") != NULL);
	CHECK(strstr(out, "fault_status") == NULL);
	CHECK(strstr(out, "fault_log: 5\n") != NULL);
	CHECK(strstr(out, "psu_cap: 600W\n") != NULL);
	CAPTURE(out, draw_panel(&s));
	CHECK(strstr(out, "Faults --/0x5") != NULL);
	CHECK(strstr(out, "-- A") != NULL);
}

/* ---- a fake hwmon sysfs directory for read_local() ---- */

static char g_hwmon[PATH_MAX];

static void sysfs_set(const char *attr, const char *val)
{
	char path[PATH_MAX];
	FILE *f;

	snprintf(path, sizeof(path), "%s/%s", g_hwmon, attr);
	f = fopen(path, "w");
	if (!f) {
		perror(path);
		return;
	}
	fprintf(f, "%s\n", val);
	fclose(f);
}

static void sysfs_del(const char *attr)
{
	char path[PATH_MAX];

	snprintf(path, sizeof(path), "%s/%s", g_hwmon, attr);
	unlink(path);
}

/* A module with every attribute: pins 12.0-12.5 V, 8.0-8.5 A. */
static void sysfs_populate(void)
{
	char a[32], v[32];

	sysfs_set("name", "wireview");
	for (int i = 0; i < 6; i++) {
		snprintf(a, sizeof(a), "in%d_input", i);
		snprintf(v, sizeof(v), "%d", 12000 + 100 * i);
		sysfs_set(a, v);
		snprintf(a, sizeof(a), "curr%d_input", i + 1);
		snprintf(v, sizeof(v), "%d", 8000 + 100 * i);
		sysfs_set(a, v);
		snprintf(a, sizeof(a), "power%d_input", i + 2);
		snprintf(v, sizeof(v), "%lld",
			 (long long)(12000 + 100 * i) * (8000 + 100 * i));
		sysfs_set(a, v);
	}
	sysfs_set("in6_input", "12250");	/* average */
	sysfs_set("in7_input", "3300");		/* vdd */
	sysfs_set("curr7_input", "49500");
	sysfs_set("power1_input", "595000000");
	sysfs_set("temp1_input", "35500");
	sysfs_set("temp2_input", "-40000");
	sysfs_set("temp4_input", "25000");	/* temp3 disconnected */
	sysfs_set("pwm1", "107");
	sysfs_set("fan1_input", "99");		/* deprecated, ignored */
	sysfs_set("power1_cap", "450000000");
	sysfs_set("psu_cap", "3");		/* deprecated, ignored */
	sysfs_set("energy1_input", "123456789012");
	sysfs_set("fault_status_raw", "513");
	sysfs_set("fault_log_raw", "65535");
	sysfs_set("intrusion0_alarm", "1");
	sysfs_set("intrusion1_alarm", "1");
	for (int i = 0; i < WV_NALARM; i++)
		sysfs_set(alarm_attrs[i].attr, "0");
	sysfs_set("temp1_alarm", "1");
	sysfs_set("power1_alarm", "1");
}

static void test_read_local(void)
{
	struct wv_snap s;

	snprintf(g_hwmon, sizeof(g_hwmon), "%s/hwmon7", g_tmpdir);
	if (mkdir(g_hwmon, 0700) != 0) {
		perror(g_hwmon);
		CHECK(0);
		return;
	}
	setenv("WIREVIEW_HWMON_PATH", g_hwmon, 1);

	/* No "name" file: not a hwmon device, and no fallback to the real
	 * /sys/class/hwmon scan. */
	CHECK_EQ_INT(read_local(&s), -1);

	sysfs_populate();
	memset(&s, 0xAB, sizeof(s));
	CHECK_EQ_INT(read_local(&s), 0);
	CHECK_EQ_STR(s.source, "local");
	CHECK_EQ_STR(s.name, "WireView Pro II");
	/* The daemon socket does not exist here: no firmware info. */
	CHECK_EQ_STR(s.fw, "");
	CHECK_EQ_STR(s.uid, "");
	CHECK(s.ok == 1);
	CHECK_EQ_INT(s.have_in, 0xFF);
	CHECK_EQ_INT(s.have_curr, 0x7F);
	CHECK_EQ_INT(s.have_power, 0x7F);
	CHECK_EQ_INT(s.in_mv[0], 12000);
	CHECK_EQ_INT(s.in_mv[5], 12500);
	CHECK_EQ_INT(s.in_mv[6], 12250);
	CHECK_EQ_INT(s.in_mv[7], 3300);
	CHECK_EQ_INT(s.curr_ma[5], 8500);
	CHECK_EQ_INT(s.curr_ma[6], 49500);
	CHECK_EQ_INT(s.power_uw[0], 595000000);	/* power1 = total */
	CHECK_EQ_INT(s.power_uw[1], 96000000);	/* power2 = pin 1 */
	CHECK_EQ_INT(s.have_temp, 0xB);
	CHECK_EQ_INT(s.temp_mc[0], 35500);
	CHECK_EQ_INT(s.temp_mc[1], -40000);
	CHECK_EQ_INT(s.temp_mc[3], 25000);
	/* pwm1 wins over fan1_input: 107/255 is 42 %. */
	CHECK_EQ_INT(s.fan, 42);
	/* power1_cap (uW) wins over psu_cap (enum 3 = 150 W). */
	CHECK_EQ_INT(s.psu_cap_w, 450);
	/* energy1_input is microjoules and does not fit in 32 bits. */
	CHECK_EQ_INT(s.have_energy, 1);
	CHECK_EQ_INT(s.energy_uj, 123456789012LL);
	/* The raw fault masks win over the intrusion alarms. */
	CHECK(s.have_fault_status && s.have_fault_log);
	CHECK_EQ_INT(s.fault_status, 513);
	CHECK_EQ_INT(s.fault_log, 65535);
	for (int i = 0; i < WV_NALARM; i++)
		CHECK_EQ_INT(s.alarm[i], (i == 0 || i == WV_NALARM - 1) ? 1 : 0);

	/* pwm1 -> percent, rounded to nearest. */
	static const struct { const char *pwm; int pct; } pwm[] = {
		{ "0", 0 }, { "1", 0 }, { "2", 1 }, { "128", 50 },
		{ "191", 75 }, { "254", 100 }, { "255", 100 },
	};
	for (size_t i = 0; i < sizeof(pwm) / sizeof(pwm[0]); i++) {
		sysfs_set("pwm1", pwm[i].pwm);
		CHECK_EQ_INT(read_local(&s), 0);
		CHECK_EQ_INT(s.fan, pwm[i].pct);
	}

	/* power1_cap is truncated to whole watts; 0 is "unknown". */
	sysfs_set("power1_cap", "599999999");
	read_local(&s);
	CHECK_EQ_INT(s.psu_cap_w, 599);
	sysfs_set("power1_cap", "0");
	read_local(&s);
	CHECK_EQ_INT(s.psu_cap_w, 0);

	/* An older module: fan1_input and the psu_cap enum, no energy, no
	 * raw fault masks, no per-channel alarms. */
	sysfs_del("pwm1");
	sysfs_del("power1_cap");
	sysfs_del("energy1_input");
	sysfs_del("fault_status_raw");
	sysfs_del("fault_log_raw");
	for (int i = 0; i < WV_NALARM; i++)
		sysfs_del(alarm_attrs[i].attr);
	memset(&s, 0xAB, sizeof(s));
	CHECK_EQ_INT(read_local(&s), 0);
	CHECK_EQ_INT(s.fan, 99);
	CHECK_EQ_INT(s.psu_cap_w, 150);
	CHECK_EQ_INT(s.have_energy, 0);
	CHECK_EQ_INT(s.energy_uj, 0);
	CHECK(s.have_fault_status && s.have_fault_log);
	CHECK_EQ_INT(s.fault_status, 1);	/* intrusion0_alarm */
	CHECK_EQ_INT(s.fault_log, 1);		/* intrusion1_alarm */
	for (int i = 0; i < WV_NALARM; i++)
		CHECK_EQ_INT(s.alarm[i], -1);

	static const struct { const char *cap; int w; } caps[] = {
		{ "0", 600 }, { "1", 450 }, { "2", 300 }, { "3", 150 },
		{ "4", 0 }, { "-1", 0 },
	};
	for (size_t i = 0; i < sizeof(caps) / sizeof(caps[0]); i++) {
		sysfs_set("psu_cap", caps[i].cap);
		read_local(&s);
		CHECK_EQ_INT(s.psu_cap_w, caps[i].w);
	}

	/* Neither generation of an attribute: unavailable. */
	sysfs_del("fan1_input");
	sysfs_del("psu_cap");
	sysfs_del("intrusion0_alarm");
	sysfs_del("intrusion1_alarm");
	read_local(&s);
	CHECK_EQ_INT(s.fan, -1);
	CHECK_EQ_INT(s.psu_cap_w, -1);
	CHECK(!s.have_fault_status && !s.have_fault_log);

	/* Stale data (the module returns ENODATA; here: no reading files)
	 * still finds the device but marks the snapshot not ok. */
	char a[32];
	for (int i = 0; i < 8; i++) {
		snprintf(a, sizeof(a), "in%d_input", i);
		sysfs_del(a);
	}
	for (int i = 1; i <= 7; i++) {
		snprintf(a, sizeof(a), "curr%d_input", i);
		sysfs_del(a);
		snprintf(a, sizeof(a), "power%d_input", i);
		sysfs_del(a);
	}
	CHECK_EQ_INT(read_local(&s), 0);
	CHECK(s.ok == 0);
	CHECK(!s.have_in && !s.have_curr && !s.have_power);
}

/* ---- sensors / sensors --json output ---- */

/* Collect the object keys of a flat JSON document, in order, as
 * "key1,key2,...": every string directly followed by ':' is a key. */
static void json_keys(const char *j, char *out, size_t cap)
{
	size_t o = 0;

	out[0] = '\0';
	while ((j = strchr(j, '"')) != NULL) {
		const char *end = strchr(j + 1, '"');
		if (!end)
			break;
		if (end[1] == ':') {
			o += (size_t)snprintf(out + o, cap - o, "%s%.*s",
					      o ? "," : "", (int)(end - j - 1), j + 1);
			if (o >= cap)
				break;
		}
		j = end + 1;
	}
}

/* The keys of wireviewd's GET /sensors, read from build_sensors_json() in
 * wireviewd.c: every \"key\": in the function, first occurrence only (the
 * no-device reply repeats host/appVersion/devices). As of this writing:
 * host,appVersion,devices,id,name,connected,hwRev,fwVer,buildString,
 * timestamp,pinVoltage,pinCurrent,tempInC,tempOutC,ext1C,ext2C,psuCapW,fan,
 * faultStatus,faultLog,sumCurrentA,sumPowerW,energyJ. */
/* Append to out (o bytes so far) the JSON keys written by the function of
 * wireviewd.c that starts with head, in order, each once. */
static void source_keys(const char *src, const char *head, char *out,
			size_t cap, size_t *o)
{
	const char *p = strstr(src, head);
	const char *end = p ? strstr(p, "\n}\n") : NULL;
	if (!end)
		return;
	while ((p = strstr(p, "\\\"")) != NULL && p < end) {
		const char *k = p + 2;
		const char *q = strstr(k, "\\\"");
		if (!q || q > end)
			break;
		size_t len = (size_t)(q - k);
		int is_key = q[2] == ':' && len > 0 && len < 32;
		for (size_t i = 0; is_key && i < len; i++)
			if (!isalnum((unsigned char)k[i]))
				is_key = 0;
		if (is_key) {
			char key[40];
			snprintf(key, sizeof(key), "%.*s", (int)len, k);
			/* skip repeats: match whole entries only */
			char pad[4096], needle[48];
			snprintf(pad, sizeof(pad), ",%s,", out);
			snprintf(needle, sizeof(needle), ",%s,", key);
			if (!strstr(pad, needle))
				*o += (size_t)snprintf(out + *o, cap - *o, "%s%s",
						       *o ? "," : "", key);
			p = q + 2;
		} else {
			p = k;
		}
	}
}

/* The keys of wireviewd's GET /sensors: the document's own (host,
 * appVersion, devices), then each device's. */
static int daemon_sensors_keys(char *out, size_t cap)
{
	static char src[256 * 1024];
	FILE *f = fopen(WV_SRCDIR "/wireviewd.c", "r");
	if (!f)
		return -1;
	size_t n = fread(src, 1, sizeof(src) - 1, f);
	fclose(f);
	src[n] = '\0';

	size_t o = 0;
	out[0] = '\0';
	source_keys(src, "static int build_sensors_json(", out, cap, &o);
	source_keys(src, "static void sensors_json_device(", out, cap, &o);
	return o ? 0 : -1;
}

static void test_sensors_output(void)
{
	static char out[16384];
	char keys[2048], want[2048];
	char *argv_json[] = { "wireviewctl", "sensors", "--json", NULL };
	char *argv_plain[] = { "wireviewctl", "sensors", NULL };
	char *argv_bad[] = { "wireviewctl", "sensors", "--xml", NULL };
	int rc = -1;

	/* The fake tree from test_read_local(), restored to a full module. */
	sysfs_populate();
	setenv("WIREVIEW_HWMON_PATH", g_hwmon, 1);

	CAPTURE(out, rc = cmd_sensors(2, argv_plain));
	CHECK_EQ_INT(rc, 0);
	CHECK(strstr(out, "pin1_voltage_mv: 12000\n") != NULL);
	CHECK(strstr(out, "vdd_mv: 3300\n") != NULL);
	CHECK(strstr(out, "total_current_ma: 49500\n") != NULL);
	CHECK(strstr(out, "total_power_uw: 595000000\n") != NULL);
	CHECK(strstr(out, "temp_onboard_out_mc: -40000\n") != NULL);
	CHECK(strstr(out, "temp_external1_mc") == NULL);
	CHECK(strstr(out, "fan_duty: 42\n") != NULL);
	CHECK(strstr(out, "psu_cap: 450W\n") != NULL);
	CHECK(strstr(out, "energy_uj: 123456789012\n") != NULL);
	CHECK(strstr(out, "fault_status: 513\n") != NULL);
	CHECK(strstr(out, "alarm_temp_onboard_in: 1\n") != NULL);
	CHECK(strstr(out, "alarm_total_power: 1\n") != NULL);
	CHECK(strstr(out, "alarm_pin1_current: 0\n") != NULL);

	CAPTURE(out, rc = cmd_sensors(3, argv_json));
	CHECK_EQ_INT(rc, 0);
	CHECK(strncmp(out, "{\"host\":\"", 9) == 0);
	CHECK(strstr(out, "\"appVersion\":\"wireviewctl\"") != NULL);
	CHECK(strstr(out, "\"connected\":true") != NULL);
	CHECK(strstr(out, "\"pinVoltage\":[12.000,12.100,12.200,12.300,12.400,12.500]") != NULL);
	CHECK(strstr(out, "\"pinCurrent\":[8.000,8.100,8.200,8.300,8.400,8.500]") != NULL);
	/* An absent temperature is -100.0, as the daemon sends it. */
	CHECK(strstr(out, "\"tempInC\":35.5,\"tempOutC\":-40.0,\"ext1C\":-100.0,\"ext2C\":25.0") != NULL);
	CHECK(strstr(out, "\"psuCapW\":450,\"fan\":42,\"faultStatus\":513,\"faultLog\":65535") != NULL);
	/* Sums from the pins: 49.5 A and the sum of (12 + 0.1i) * (8 + 0.1i). */
	CHECK(strstr(out, "\"sumCurrentA\":49.500,\"sumPowerW\":606.550") != NULL);
	CHECK(strstr(out, "\"energyJ\":123456.789}") != NULL);
	CHECK(strcmp(out + strlen(out) - 3, "]}\n") == 0);

	/* Same keys, same order as wireviewd's GET /sensors. The extracted
	 * list is sanity-checked at both ends so a broken extractor cannot
	 * pass by returning next to nothing. */
	json_keys(out, keys, sizeof(keys));
	want[0] = '\0';
	CHECK_EQ_INT(daemon_sensors_keys(want, sizeof(want)), 0);
	CHECK(strncmp(want, "host,appVersion,devices,id,name,connected,", 42) == 0);
	CHECK(strlen(want) > 8 && strcmp(want + strlen(want) - 8, ",energyJ") == 0);
	CHECK_EQ_STR(keys, want);

	/* A module without energy1_input: energyJ is left out. */
	sysfs_del("energy1_input");
	CAPTURE(out, rc = cmd_sensors(3, argv_json));
	CHECK_EQ_INT(rc, 0);
	CHECK(strstr(out, "energyJ") == NULL);
	CHECK(strstr(out, "\"sumPowerW\":606.550}]}") != NULL);
	CAPTURE(out, rc = cmd_sensors(2, argv_plain));
	CHECK(strstr(out, "energy_uj") == NULL);

	/* No wireview hwmon device: an empty device list, exit 1. */
	sysfs_del("name");
	QUIET(CAPTURE(out, rc = cmd_sensors(3, argv_json)));
	CHECK_EQ_INT(rc, 1);
	CHECK(strstr(out, "\"appVersion\":\"wireviewctl\",\"devices\":[]}\n") != NULL);
	QUIET(CAPTURE(out, rc = cmd_sensors(2, argv_plain)));
	CHECK_EQ_INT(rc, 1);
	CHECK_EQ_STR(out, "");

	/* Unknown option. */
	QUIET(CAPTURE(out, rc = cmd_sensors(3, argv_bad)));
	CHECK_EQ_INT(rc, 1);

	unsetenv("WIREVIEW_HWMON_PATH");
}

/* ---- a fake wireviewd on a Unix socket ---- */

/*
 * A child process that serves the command socket at g_sock_path: it answers
 * GET_DEVICE_INFO with status and reply, and any other command with
 * RESP_ERROR. Every command byte it receives is appended to the log file
 * "daemon.log" in the temp dir, so a test can tell what reached the daemon.
 */
static pid_t fake_daemon_start(uint8_t status, const uint8_t *reply, size_t len)
{
	char logpath[PATH_MAX];
	struct sockaddr_un addr = { .sun_family = AF_UNIX };

	snprintf(g_sock_path, sizeof(g_sock_path), "%s/wireviewd.sock", g_tmpdir);
	snprintf(logpath, sizeof(logpath), "%s/daemon.log", g_tmpdir);
	unlink(g_sock_path);
	unlink(logpath);
	snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", g_sock_path);
	int lfd = socket(AF_UNIX, SOCK_STREAM, 0);
	if (lfd < 0 || bind(lfd, (struct sockaddr *)&addr, sizeof(addr)) != 0 ||
	    listen(lfd, 8) != 0) {
		perror("fake daemon");
		if (lfd >= 0)
			close(lfd);
		return -1;
	}
	fflush(stdout);
	fflush(stderr);
	pid_t pid = fork();
	if (pid != 0) {
		close(lfd);
		return pid;
	}
	for (;;) {
		int c = accept(lfd, NULL, NULL);
		if (c < 0)
			continue;
		uint8_t hdr[3], payload[1024];
		if (read_full(c, hdr, 3) == 0) {
			size_t plen = (size_t)(hdr[1] | hdr[2] << 8);
			if (plen <= sizeof(payload) && read_full(c, payload, plen) == 0) {
				int log = open(logpath, O_WRONLY | O_CREAT | O_APPEND, 0600);
				if (log >= 0) {
					char line[8];
					int n = snprintf(line, sizeof(line), "%02x\n", hdr[0]);
					if (write(log, line, (size_t)n) < 0)
						_exit(1);
					close(log);
				}
				uint8_t rh[3] = { RESP_ERROR, 0, 0 };
				if (hdr[0] == WCMD_GET_DEVICE_INFO) {
					rh[0] = status;
					rh[1] = (uint8_t)(len & 0xFF);
					rh[2] = (uint8_t)(len >> 8);
				}
				if (write(c, rh, 3) == 3 && hdr[0] == WCMD_GET_DEVICE_INFO && len)
					if (write(c, reply, len) < 0)
						_exit(1);
			}
		}
		close(c);
	}
}

static void fake_daemon_stop(pid_t pid)
{
	if (pid > 0) {
		kill(pid, SIGKILL);
		waitpid(pid, NULL, 0);
	}
	unlink(g_sock_path);
	snprintf(g_sock_path, sizeof(g_sock_path), "/nonexistent/wireviewd.sock");
}

/* A GET_DEVICE_INFO reply: fw, config 2, UID 00..0B, build string with its
 * NUL, then vendor and product unless product is negative (a daemon that
 * predates the editions). Returns the length. */
static size_t devinfo_reply_fw(uint8_t *buf, int fw, const char *build,
			       int vendor, int product)
{
	size_t n = 0;
	buf[n++] = (uint8_t)fw;
	buf[n++] = 2;
	for (int i = 0; i < 12; i++)
		buf[n++] = (uint8_t)i;
	memcpy(buf + n, build, strlen(build) + 1);
	n += strlen(build) + 1;
	if (product >= 0) {
		buf[n++] = (uint8_t)vendor;
		buf[n++] = (uint8_t)product;
	}
	return n;
}

static size_t devinfo_reply(uint8_t *buf, const char *build, int vendor, int product)
{
	return devinfo_reply_fw(buf, 5, build, vendor, product);
}

static void test_parse_device_info(void)
{
	uint8_t buf[256];
	struct wv_devinfo di;
	size_t n;

	/* A daemon that reports the product. */
	n = devinfo_reply(buf, "TG-WV-PRO2-FW_20260902_0741", 0xEF, 6);
	CHECK_EQ_INT(parse_device_info(buf, n, &di), 0);
	CHECK_EQ_INT(di.fw, 5);
	CHECK_EQ_INT(di.cfg_ver, 2);
	CHECK_EQ_INT(di.uid[11], 11);
	CHECK_EQ_STR(di.build, "TG-WV-PRO2-FW_20260902_0741");
	CHECK_EQ_INT(di.vendor, 0xEF);
	CHECK_EQ_INT(di.product, 6);
	CHECK_EQ_INT(di.product_reported, 1);

	/* An older daemon ends at the NUL: EF05 is assumed. */
	n = devinfo_reply(buf, "b", 0, -1);
	memset(&di, 0xAB, sizeof(di));
	CHECK_EQ_INT(parse_device_info(buf, n, &di), 0);
	CHECK_EQ_STR(di.build, "b");
	CHECK_EQ_INT(di.vendor, 0xEF);
	CHECK_EQ_INT(di.product, 5);
	CHECK_EQ_INT(di.product_reported, 0);

	/* One byte after the NUL is not a vendor/product pair. */
	buf[n] = 0xEF;
	CHECK_EQ_INT(parse_device_info(buf, n + 1, &di), 0);
	CHECK_EQ_INT(di.product_reported, 0);
	CHECK_EQ_INT(di.product, 5);

	/* Extra bytes past the pair are ignored. */
	n = devinfo_reply(buf, "b", 0xEF, 5);
	buf[n] = 0x77;
	CHECK_EQ_INT(parse_device_info(buf, n + 1, &di), 0);
	CHECK_EQ_INT(di.product_reported, 1);
	CHECK_EQ_INT(di.product, 5);

	/* No build string at all, and a build string without its NUL. */
	CHECK_EQ_INT(parse_device_info(buf, 14, &di), 0);
	CHECK_EQ_STR(di.build, "");
	CHECK_EQ_INT(di.product_reported, 0);
	n = devinfo_reply(buf, "abc", 0, -1);
	CHECK_EQ_INT(parse_device_info(buf, n - 1, &di), 0);
	CHECK_EQ_STR(di.build, "abc");
	CHECK_EQ_INT(di.product_reported, 0);

	/* Shorter than the fixed part. */
	CHECK_EQ_INT(parse_device_info(buf, 13, &di), -1);
	CHECK_EQ_INT(parse_device_info(buf, 0, &di), -1);

	/* A build string longer than the field is cut, and the pair after
	 * it is still found. */
	char longb[100];
	memset(longb, 'x', 99);
	longb[99] = '\0';
	n = devinfo_reply(buf, longb, 0xEF, 6);
	CHECK_EQ_INT(parse_device_info(buf, n, &di), 0);
	CHECK_EQ_INT(strlen(di.build), sizeof(di.build) - 1);
	CHECK_EQ_INT(di.product, 6);

	CHECK_EQ_STR(edition_name(0xEF, 5), "WireView Pro II");
	CHECK_EQ_STR(edition_name(0xEF, 6), "WireView Pro II Noctua Edition");
	CHECK_EQ_STR(edition_name(0xEF, 7), "WireView II");
	CHECK_EQ_STR(edition_name(0xEF, 8), "WireView II Phanteks Edition");
	CHECK(edition_name(0xEF, 9) == NULL);
	CHECK(edition_name(0xEE, 5) == NULL);
	CHECK(is_wv2(0xEF, 7));
	CHECK(is_wv2(0xEF, 8));
	CHECK(!is_wv2(0xEF, 5));
	CHECK(!is_wv2(0xEF, 6));
	CHECK(!is_wv2(0xEE, 8));
}

/* info, sensors --json and the snapshot name against a fake daemon, new
 * (vendor/product after the build string) and old (none). */
static void test_device_edition(void)
{
	static char out[16384];
	char keys[2048], want[2048];
	uint8_t buf[256];
	struct wv_snap s;
	char *argv_json[] = { "wireviewctl", "sensors", "--json", NULL };
	int rc = -1;
	pid_t pid;

	sysfs_populate();
	setenv("WIREVIEW_HWMON_PATH", g_hwmon, 1);

	/* A Noctua Edition behind a daemon that reports it. */
	size_t n = devinfo_reply(buf, "TG-WV-PRO2-FW_20260902_0741", 0xEF, 6);
	pid = fake_daemon_start(RESP_OK, buf, n);
	CHECK(pid > 0);
	CAPTURE(out, rc = cmd_info());
	CHECK_EQ_INT(rc, 0);
	CHECK(strstr(out, "firmware: 5\nconfig_version: 2\n"
		      "uid: 000102030405060708090a0b\n"
		      "build: TG-WV-PRO2-FW_20260902_0741\n"
		      "product: EF06\n"
		      "edition: WireView Pro II Noctua Edition\n") != NULL);

	CHECK_EQ_INT(read_local(&s), 0);
	CHECK_EQ_STR(s.name, "WireView Pro II Noctua Edition");
	CHECK_EQ_STR(s.hwrev, "EF06");
	CHECK_EQ_STR(s.fw, "5");
	CHECK_EQ_STR(s.uid, "000102030405060708090A0B");
	CAPTURE(out, draw_panel(&s));
	CHECK(strstr(out, "WireView Pro II Noctua Edition") != NULL);

	CAPTURE(out, rc = cmd_sensors(3, argv_json));
	CHECK_EQ_INT(rc, 0);
	CHECK(strstr(out, "\"id\":\"000102030405060708090A0B\","
		      "\"name\":\"WireView Pro II Noctua Edition\",\"connected\":true,"
		      "\"hwRev\":\"EF06\",\"fwVer\":\"5\","
		      "\"buildString\":\"TG-WV-PRO2-FW_20260902_0741\"") != NULL);
	/* Still the daemon's key set and order. */
	json_keys(out, keys, sizeof(keys));
	CHECK_EQ_INT(daemon_sensors_keys(want, sizeof(want)), 0);
	CHECK_EQ_STR(keys, want);
	fake_daemon_stop(pid);

	/* A Pro II behind a daemon that reports it. */
	n = devinfo_reply(buf, "b", 0xEF, 5);
	pid = fake_daemon_start(RESP_OK, buf, n);
	CAPTURE(out, rc = cmd_info());
	CHECK(strstr(out, "product: EF05\nedition: WireView Pro II\n") != NULL);
	CHECK_EQ_INT(read_local(&s), 0);
	CHECK_EQ_STR(s.name, "WireView Pro II");
	CHECK_EQ_STR(s.hwrev, "EF05");
	fake_daemon_stop(pid);

	/* A product this tool does not know: the id, no edition name. */
	n = devinfo_reply(buf, "b", 0xEF, 9);
	pid = fake_daemon_start(RESP_OK, buf, n);
	CAPTURE(out, rc = cmd_info());
	CHECK(strstr(out, "product: EF09\nedition: unknown\n") != NULL);
	CHECK_EQ_INT(read_local(&s), 0);
	CHECK_EQ_STR(s.name, "WireView Pro II");
	CHECK_EQ_STR(s.hwrev, "EF09");
	fake_daemon_stop(pid);

	/* The WireView II Phanteks Edition. */
	n = devinfo_reply(buf, "b", 0xEF, 8);
	pid = fake_daemon_start(RESP_OK, buf, n);
	CAPTURE(out, rc = cmd_info());
	CHECK(strstr(out, "product: EF08\nedition: WireView II Phanteks Edition\n") != NULL);
	CHECK_EQ_INT(read_local(&s), 0);
	CHECK_EQ_STR(s.name, "WireView II Phanteks Edition");
	CHECK_EQ_STR(s.hwrev, "EF08");
	fake_daemon_stop(pid);

	/* Today's daemon: nothing after the build string. */
	n = devinfo_reply(buf, "TG-WV-PRO2-FW_20260706_1047", 0, -1);
	pid = fake_daemon_start(RESP_OK, buf, n);
	CAPTURE(out, rc = cmd_info());
	CHECK_EQ_INT(rc, 0);
	CHECK(strstr(out, "build: TG-WV-PRO2-FW_20260706_1047\n"
		      "product: EF05 (assumed: this wireviewd does not report it)\n"
		      "edition: WireView Pro II\n") != NULL);
	CHECK_EQ_INT(read_local(&s), 0);
	CHECK_EQ_STR(s.name, "WireView Pro II");
	CHECK_EQ_STR(s.hwrev, "");
	CHECK_EQ_STR(s.build, "TG-WV-PRO2-FW_20260706_1047");
	CAPTURE(out, rc = cmd_sensors(3, argv_json));
	CHECK(strstr(out, "\"name\":\"WireView Pro II\",\"connected\":true,"
		      "\"hwRev\":\"\",\"fwVer\":\"5\"") != NULL);
	fake_daemon_stop(pid);

	/* Daemon up, device unplugged: info fails, the snapshot keeps the
	 * defaults. */
	pid = fake_daemon_start(RESP_NOT_CONNECTED, NULL, 0);
	QUIET(CAPTURE(out, rc = cmd_info()));
	CHECK_EQ_INT(rc, 1);
	CHECK_EQ_STR(out, "");
	CHECK_EQ_INT(read_local(&s), 0);
	CHECK_EQ_STR(s.name, "WireView Pro II");
	CHECK_EQ_STR(s.fw, "");
	fake_daemon_stop(pid);

	/* Remote: hwRev and name come from /sensors. */
	static const char body[] =
		"{\"devices\":[{\"id\":\"AA\",\"name\":\"WireView Pro II Noctua Edition\","
		"\"hwRev\":\"EF06\"},{\"id\":\"BB\",\"hwRev\":\"\"}]}";
	struct wv_snap r[2];
	CHECK_EQ_INT(parse_remote("h", body, r, 2), 2);
	CHECK_EQ_STR(r[0].name, "WireView Pro II Noctua Edition");
	CHECK_EQ_STR(r[0].hwrev, "EF06");
	CHECK_EQ_STR(r[1].name, "WireView Pro II");
	CHECK_EQ_STR(r[1].hwrev, "");

	unsetenv("WIREVIEW_HWMON_PATH");
}

/* ---- flash gates ---- */

/* The command bytes the fake daemon received since the last call, one
 * "xx\n" line each. */
static void fake_daemon_log(char *out, size_t cap)
{
	char path[PATH_MAX];
	snprintf(path, sizeof(path), "%s/daemon.log", g_tmpdir);
	FILE *f = fopen(path, "r");
	size_t n = f ? fread(out, 1, cap - 1, f) : 0;
	out[n] = '\0';
	if (f)
		fclose(f);
	unlink(path);
}

static void test_parse_build_time(void)
{
	long long t = -1;

	/* Valid: the upstream build strings, and a date anywhere in the
	 * string, with anything but a digit after it. */
	CHECK_EQ_INT(parse_build_time("TG-WV-PRO2-FW_20260902_0741", &t), 1);
	CHECK_EQ_INT(t, 202609020741LL);
	CHECK_EQ_INT(parse_build_time("TG-WV-PRO2-FW_20260706_1047", &t), 1);
	CHECK_EQ_INT(t, 202607061047LL);
	CHECK_EQ_INT(parse_build_time("x_20260902_0741-rc1", &t), 1);
	CHECK_EQ_INT(t, 202609020741LL);
	CHECK_EQ_INT(parse_build_time("_20000101_0000", &t), 1);
	CHECK_EQ_INT(t, 200001010000LL);
	CHECK_EQ_INT(parse_build_time("a_12345_b_20241231_2359", &t), 1);
	CHECK_EQ_INT(t, 202412312359LL);
	/* Leap days: 2024 and 2000 have one, 2025 and 1900 do not. */
	CHECK_EQ_INT(parse_build_time("_20240229_1200", &t), 1);
	CHECK_EQ_INT(parse_build_time("_20000229_1200", &t), 1);

	/* Missing. */
	t = -1;
	CHECK_EQ_INT(parse_build_time(NULL, &t), 0);
	CHECK_EQ_INT(parse_build_time("", &t), 0);
	CHECK_EQ_INT(parse_build_time("WV2 2025-06-01 build 42", &t), 0);
	CHECK_EQ_INT(parse_build_time("20260902_0741", &t), 0);	/* no leading _ */
	CHECK_EQ_INT(parse_build_time("FW_20260902-0741", &t), 0);
	CHECK_EQ_INT(parse_build_time("FW_2026090_0741", &t), 0);	/* 7 digits */
	CHECK_EQ_INT(parse_build_time("FW_20260902_074", &t), 0);	/* 3 digits */
	CHECK_EQ_INT(parse_build_time("FW_20260902_07411", &t), 0);	/* a 5th digit */
	CHECK_EQ_INT(parse_build_time("FW_202609021_0741", &t), 0);
	CHECK_EQ_INT(t, -1);

	/* Malformed dates and times. */
	static const char *const bad[] = {
		"_20261301_0000", "_20260001_0000", "_20260100_0000", "_20260132_0000",
		"_20260431_0000", "_20250229_0000", "_19000229_0000", "_00000101_0000",
		"_20260902_2400", "_20260902_0060", "_20260902_9999",
	};
	for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
		if (parse_build_time(bad[i], &t))
			fprintf(stderr, "  accepted %s\n", bad[i]);
		CHECK_EQ_INT(parse_build_time(bad[i], &t), 0);
	}
	/* The first match decides, as upstream's Regex.Match: a bad first
	 * date is not rescued by a good second one. */
	CHECK_EQ_INT(parse_build_time("_20261399_0000_20260902_0741", &t), 0);
}

static void test_fw_compare(void)
{
	static const char *const b0706 = "TG-WV-PRO2-FW_20260706_1047";
	static const char *const b0902 = "TG-WV-PRO2-FW_20260902_0741";
	static const struct {
		int iv; const char *ib; int dv; const char *db; enum fw_cmp want;
	} m[] = {
		/* The version decides first, whatever the dates say. */
		{ 6, b0706, 5, b0902, FW_NEWER },
		{ 4, b0902, 5, b0706, FW_OLDER },
		{ 6, "none", 5, "none", FW_NEWER },
		{ 5, "none", 6, "", FW_OLDER },
		/* Same version: the build time. */
		{ 5, b0902, 5, b0706, FW_NEWER },
		{ 5, b0706, 5, b0902, FW_OLDER },
		{ 5, b0902, 5, b0902, FW_SAME },
		{ 5, "A_20260902_0741", 5, b0902, FW_SAME },	/* by time, not text */
		{ 5, "_20260902_0742", 5, b0902, FW_NEWER },	/* one minute */
		/* Same version, a date missing on either side: unknown. */
		{ 5, "custom", 5, b0706, FW_CMP_UNKNOWN },
		{ 5, b0902, 5, "", FW_CMP_UNKNOWN },
		{ 5, "", 5, "", FW_CMP_UNKNOWN },
		{ 5, "_20261301_0000", 5, b0706, FW_CMP_UNKNOWN },
		/* No image version. */
		{ -1, b0902, 5, b0706, FW_CMP_UNKNOWN },
	};
	for (size_t i = 0; i < sizeof(m) / sizeof(m[0]); i++) {
		enum fw_cmp got = fw_compare(m[i].iv, m[i].ib, m[i].dv, m[i].db);
		if (got != m[i].want)
			fprintf(stderr, "  case %zu: %d, want %d\n", i, got, m[i].want);
		CHECK_EQ_INT(got, m[i].want);
	}
}

static void test_fw_product_alias(void)
{
	CHECK_EQ_INT(fw_product_for(0xEF, 6), 5);	/* Noctua Edition -> Pro II */
	CHECK_EQ_INT(fw_product_for(0xEF, 5), 5);
	CHECK_EQ_INT(fw_product_for(0xEF, 7), 7);	/* no alias: itself */
	CHECK_EQ_INT(fw_product_for(0xEF, 8), 8);
	CHECK_EQ_INT(fw_product_for(0xEE, 6), 6);	/* the alias is per vendor */
}

static struct fw_ident mk_image(int vendor, int product, int ver, const char *build)
{
	struct fw_ident id;
	memset(&id, 0, sizeof(id));
	id.known = vendor >= 0;
	id.vendor = (uint8_t)vendor;
	id.product = (uint8_t)product;
	id.version = id.known ? ver : -1;
	snprintf(id.name, sizeof(id.name), "Thermal Grizzly WireView Pro II");
	snprintf(id.build, sizeof(id.build), "%s", build);
	return id;
}

static struct wv_devinfo mk_device(int vendor, int product, int fw, const char *build)
{
	struct wv_devinfo d;
	memset(&d, 0, sizeof(d));
	d.vendor = (uint8_t)vendor;
	d.product = (uint8_t)product;
	d.product_reported = 1;
	d.fw = (uint8_t)fw;
	snprintf(d.build, sizeof(d.build), "%s", build);
	return d;
}

static void test_flash_verdict(void)
{
	static const char *const b0706 = "TG-WV-PRO2-FW_20260706_1047";
	static const char *const b0902 = "TG-WV-PRO2-FW_20260902_0741";
	static const struct {
		int iv, ip, iver; const char *ib;	/* image vendor < 0: no ids */
		int dv, dp, dver; const char *db;	/* device vendor < 0: unreachable */
		enum flash_verdict want;
	} m[] = {
		/* Pro II device, Pro II image: the build comparison. */
		{ 0xEF, 5, 5, b0902,  0xEF, 5, 5, b0706,  FV_NEWER },
		{ 0xEF, 5, 5, b0706,  0xEF, 5, 5, b0706,  FV_SAME },
		{ 0xEF, 5, 5, b0706,  0xEF, 5, 5, b0902,  FV_OLDER },
		{ 0xEF, 5, 4, b0902,  0xEF, 5, 5, b0706,  FV_OLDER },	/* version first */
		{ 0xEF, 5, 6, b0706,  0xEF, 5, 5, b0902,  FV_NEWER },
		{ 0xEF, 5, 5, "mine", 0xEF, 5, 5, b0706,  FV_UNKNOWN },
		{ 0xEF, 5, 5, b0902,  0xEF, 5, 5, "",     FV_UNKNOWN },
		/* Product gate. */
		{ 0xEF, 6, 5, b0902,  0xEF, 5, 5, b0706,  FV_WRONG_PRODUCT },	/* no reverse alias */
		{ 0xEF, 5, 5, b0902,  0xEF, 7, 5, b0706,  FV_WRONG_PRODUCT },
		{ 0xEF, 7, 5, b0902,  0xEF, 7, 5, b0706,  FV_NEWER },	/* no alias: same id */
		{ 0xEE, 5, 5, b0902,  0xEF, 5, 5, b0706,  FV_WRONG_PRODUCT },
		{ 0xFF, 0xFF, 0xFF, "", 0xEF, 5, 5, b0706, FV_WRONG_PRODUCT },	/* erased */
		{ -1, 0, 0, "",       0xEF, 5, 5, b0706,  FV_WRONG_PRODUCT },	/* no ids */
		/* Noctua Edition: the EF05 image through the alias, only from
		 * 2026-09-02 on. */
		{ 0xEF, 5, 5, b0902,  0xEF, 6, 5, b0706,  FV_NEWER },
		{ 0xEF, 5, 5, b0902,  0xEF, 6, 5, b0902,  FV_SAME },
		{ 0xEF, 5, 5, "_20260902_0000", 0xEF, 6, 5, b0902, FV_OLDER },
		{ 0xEF, 5, 5, "_20261001_0000", 0xEF, 6, 5, b0902, FV_NEWER },
		{ 0xEF, 5, 5, b0706,  0xEF, 6, 5, b0706,  FV_PRE_NOCTUA },
		{ 0xEF, 5, 5, "_20260901_2359", 0xEF, 6, 5, "", FV_PRE_NOCTUA },
		{ 0xEF, 5, 6, b0706,  0xEF, 6, 5, b0706,  FV_PRE_NOCTUA },	/* even v06 */
		{ 0xEF, 5, 5, "mine", 0xEF, 6, 5, b0706,  FV_PRE_NOCTUA },	/* no date */
		{ 0xEF, 6, 5, b0902,  0xEF, 6, 5, b0706,  FV_WRONG_PRODUCT },	/* EF06 image */
		/* The product gate comes before the date rule. */
		{ 0xEF, 7, 5, b0706,  0xEF, 6, 5, b0706,  FV_WRONG_PRODUCT },
		/* Unreachable device: nothing to check against. */
		{ 0xEF, 5, 5, b0902,  -1, 0, 0, "",       FV_NO_DEVICE },
		{ -1, 0, 0, "",       -1, 0, 0, "",       FV_NO_DEVICE },
	};
	for (size_t i = 0; i < sizeof(m) / sizeof(m[0]); i++) {
		struct fw_ident img = mk_image(m[i].iv, m[i].ip, m[i].iver, m[i].ib);
		struct wv_devinfo dev = mk_device(m[i].dv, m[i].dp, m[i].dver, m[i].db);
		enum flash_verdict got = flash_verdict(&img, m[i].dv < 0 ? NULL : &dev);
		if (got != m[i].want)
			fprintf(stderr, "  case %zu: verdict %d, want %d\n", i, got, m[i].want);
		CHECK_EQ_INT(got, m[i].want);
	}

	/* Which verdicts refuse without --force. */
	CHECK(!flash_refused(FV_NEWER));
	CHECK(!flash_refused(FV_UNKNOWN));
	CHECK(!flash_refused(FV_NO_DEVICE));
	CHECK(flash_refused(FV_SAME));
	CHECK(flash_refused(FV_OLDER));
	CHECK(flash_refused(FV_WRONG_PRODUCT));
	CHECK(flash_refused(FV_PRE_NOCTUA));

	/* The BuildStruct as fw_image_ident() reads it from an image. */
	uint8_t raw[300];
	struct fw_ident id;
	memset(raw, 0, sizeof(raw));
	raw[192] = 0xEF;
	raw[193] = 5;
	raw[194] = 5;
	memcpy(raw + 195, "Thermal Grizzly WireView Pro II", 31);
	memcpy(raw + 227, b0902, strlen(b0902));
	fw_image_ident(raw, sizeof(raw), &id);
	CHECK(id.known && id.vendor == 0xEF && id.product == 5 && id.version == 5);
	CHECK_EQ_STR(id.name, "Thermal Grizzly WireView Pro II");
	CHECK_EQ_STR(id.build, b0902);
	fw_image_ident(raw, 195, &id);		/* ids, but no name or build */
	CHECK(id.known && id.version == 5);
	CHECK_EQ_STR(id.build, "");
	fw_image_ident(raw, 194, &id);		/* the version byte is missing */
	CHECK(!id.known && id.version == -1);
}

/* flash_check(): the summary, the verdict line, and --force. */
static void test_flash_check(void)
{
	static char out[4096];
	struct fw_ident img = mk_image(0xEF, 5, 5, "TG-WV-PRO2-FW_20260706_1047");
	struct wv_devinfo dev = mk_device(0xEF, 5, 5, "TG-WV-PRO2-FW_20260706_1047");
	int rc = -1;

	QUIET(CAPTURE(out, rc = flash_check(&img, 0, &dev, 0)));
	CHECK_EQ_INT(rc, 1);
	CHECK(strstr(out, "device:  WireView Pro II (EF05), firmware v05, "
		      "build TG-WV-PRO2-FW_20260706_1047\n") != NULL);
	CHECK(strstr(out, "image:   Thermal Grizzly WireView Pro II (EF05), firmware v05, "
		      "build TG-WV-PRO2-FW_20260706_1047\n") != NULL);
	CHECK(strstr(out, "verdict: same: the device already runs this build\n") != NULL);

	/* --force goes on, and says so. */
	CAPTURE(out, rc = flash_check(&img, 0, &dev, 1));
	CHECK_EQ_INT(rc, 0);
	CHECK(strstr(out, "--force: flashing anyway\n") != NULL);

	/* An older daemon: the product is marked as assumed. */
	dev.product_reported = 0;
	snprintf(img.build, sizeof(img.build), "TG-WV-PRO2-FW_20260902_0741");
	CAPTURE(out, rc = flash_check(&img, 0, &dev, 0));
	CHECK_EQ_INT(rc, 0);
	CHECK(strstr(out, "device:  WireView Pro II (EF05, assumed)") != NULL);
	CHECK(strstr(out, "verdict: newer: ") != NULL);
	CHECK(strstr(out, "--force") == NULL);

	/* Undated builds: which one, and a warning. */
	snprintf(dev.build, sizeof(dev.build), "custom build");
	CAPTURE(out, rc = flash_check(&img, 0, &dev, 0));
	CHECK_EQ_INT(rc, 0);
	CHECK(strstr(out, "verdict: unknown: the builds cannot be compared\n") != NULL);
	CHECK(strstr(out, "warning: the device build string has no _yyyyMMdd_HHmm date\n") != NULL);
	CHECK(strstr(out, "warning: the image build string") == NULL);

	/* Wrong product names both. */
	dev = mk_device(0xEF, 9, 5, "TG-WV-PRO2-FW_20260706_1047");
	QUIET(CAPTURE(out, rc = flash_check(&img, 0, &dev, 0)));
	CHECK_EQ_INT(rc, 1);
	CHECK(strstr(out, "device:  unknown edition (EF09)") != NULL);
	CHECK(strstr(out, "verdict: wrong product: the image is for EF05, the device (EF09) "
		      "takes EF09\n") != NULL);

	/* The WireView II family takes no Pro II image. */
	dev = mk_device(0xEF, 8, 5, "TG-WV-PRO2-FW_20260706_1047");
	QUIET(CAPTURE(out, rc = flash_check(&img, 0, &dev, 0)));
	CHECK_EQ_INT(rc, 1);
	CHECK(strstr(out, "device:  WireView II Phanteks Edition (EF08)") != NULL);
	CHECK(strstr(out, "verdict: wrong product: the image is for EF05, the device (EF08) "
		      "takes EF08\n") != NULL);

	/* Noctua Edition, an image from before its support. */
	dev = mk_device(0xEF, 6, 5, "TG-WV-PRO2-FW_20260902_0741");
	snprintf(img.build, sizeof(img.build), "TG-WV-PRO2-FW_20260706_1047");
	QUIET(CAPTURE(out, rc = flash_check(&img, 0, &dev, 0)));
	CHECK_EQ_INT(rc, 1);
	CHECK(strstr(out, "device:  WireView Pro II Noctua Edition (EF06)") != NULL);
	CHECK(strstr(out, "verdict: too old: the image was built before 2026-09-02") != NULL);
	CAPTURE(out, rc = flash_check(&img, 0, &dev, 1));
	CHECK_EQ_INT(rc, 0);

	/* No device: the gates cannot run, flash goes on to the prompt. */
	CAPTURE(out, rc = flash_check(&img, DEVINFO_NO_DAEMON, &dev, 0));
	CHECK_EQ_INT(rc, 0);
	CHECK(strstr(out, "device:  unknown: wireviewd is not reachable\n") != NULL);
	CHECK(strstr(out, "cannot verify the image against the device") != NULL);
	CAPTURE(out, rc = flash_check(&img, DEVINFO_NOT_CONNECTED, &dev, 0));
	CHECK_EQ_INT(rc, 0);
	CHECK(strstr(out, "wireviewd has no device connected") != NULL);
}

/* Write a 300-byte image at 0x08000000 with a BuildStruct as Intel HEX;
 * its path goes to path (PATH_MAX bytes). */
static void write_gate_image(char *path, const char *name, int vendor, int product,
			     int ver, const char *build)
{
	static char hex[8192];
	uint8_t img[300];

	memset(img, 0, sizeof(img));
	img[0] = 0x00; img[1] = 0x80; img[2] = 0x00; img[3] = 0x20;
	img[192] = (uint8_t)vendor;
	img[193] = (uint8_t)product;
	img[194] = (uint8_t)ver;
	memcpy(img + 195, "Thermal Grizzly WireView Pro II", 31);
	memcpy(img + 227, build, strlen(build));
	hex_image(hex, 0x08000000u, img, sizeof(img));
	const char *p = write_file(name, hex, strlen(hex));
	snprintf(path, PATH_MAX, "%s", p ? p : "/nonexistent");
}

/* cmd_flash() with stdin at EOF, so a prompt answers no; stdout into out
 * (16 KiB), stderr discarded. */
static int flash_no_stdin(const char *path, int yes, int force, char out[16384])
{
	static char big[16384];
	int rc = -1;

	int saved_in = dup(0);
	int nullfd = open("/dev/null", O_RDONLY);
	if (nullfd >= 0) { dup2(nullfd, 0); close(nullfd); }
	clearerr(stdin);
	QUIET(CAPTURE(big, rc = cmd_flash(path, yes, force)));
	memcpy(out, big, sizeof(big));
	if (saved_in >= 0) { dup2(saved_in, 0); close(saved_in); }
	clearerr(stdin);
	return rc;
}

/*
 * A refused flash sends the daemon nothing but the read-only LIST_DEVICES
 * (0c, is the target clear?) and GET_DEVICE_INFO (01), even with -y: no
 * ENTER_BOOTLOADER, no dfu-util. Cases that pass the gates are run without
 * -y and with stdin at EOF, so they stop at the prompt; they list the
 * devices once more for the target's USB port.
 */
static void test_cmd_flash_gates(void)
{
	static char out[16384];
	char log[256];
	uint8_t buf[256];
	size_t n;
	pid_t pid;
	int rc;
	static char same_path[PATH_MAX], older_path[PATH_MAX], other_path[PATH_MAX];
	static char pre_path[PATH_MAX], newer_path[PATH_MAX];

	/* The same build as the device; a lower version with a later date
	 * (the version decides); another product; and for the Noctua
	 * Edition a build from before and one from 2026-09-02. */
	write_gate_image(same_path, "gate-same.hex", 0xEF, 5, 5, "TG-WV-PRO2-FW_20260706_1047");
	write_gate_image(older_path, "gate-older.hex", 0xEF, 5, 4, "TG-WV-PRO2-FW_20261231_2359");
	write_gate_image(other_path, "gate-other.hex", 0xEF, 7, 5, "TG-WV-PRO2-FW_20261231_2359");
	write_gate_image(pre_path, "gate-pre.hex", 0xEF, 5, 5, "TG-WV-PRO2-FW_20260706_1047");
	write_gate_image(newer_path, "gate-newer.hex", 0xEF, 5, 5, "TG-WV-PRO2-FW_20260902_0741");

	/* A Pro II on today's daemon (no product bytes), build 0706. */
	n = devinfo_reply(buf, "TG-WV-PRO2-FW_20260706_1047", 0, -1);
	pid = fake_daemon_start(RESP_OK, buf, n);
	CHECK(pid > 0);

	const struct { const char *path; const char *verdict; } refused[] = {
		{ same_path,  "verdict: same: the device already runs this build\n" },
		{ older_path, "verdict: older: " },
		{ other_path, "verdict: wrong product: the image is for EF07" },
	};
	for (size_t i = 0; i < sizeof(refused) / sizeof(refused[0]); i++) {
		/* -y does not get past a gate. */
		rc = flash_no_stdin(refused[i].path, 1, 0, out);
		CHECK_EQ_INT(rc, 1);
		CHECK(strstr(out, refused[i].verdict) != NULL);
		CHECK(strstr(out, "Flash this image") == NULL);
		CHECK(strstr(out, "entering bootloader") == NULL);
		CHECK(strstr(out, "running: dfu-util") == NULL);
		fake_daemon_log(log, sizeof(log));
		CHECK_EQ_STR(log, "0c\n01\n");
	}

	/* A newer build passes the gates and stops at the prompt. */
	rc = flash_no_stdin(newer_path, 0, 0, out);
	CHECK_EQ_INT(rc, 1);
	CHECK(strstr(out, "verdict: newer: ") != NULL);
	CHECK(strstr(out, "entering bootloader") == NULL);
	fake_daemon_log(log, sizeof(log));
	CHECK_EQ_STR(log, "0c\n01\n0c\n");
	/* --force passes a refused one on to the prompt the same way. */
	rc = flash_no_stdin(same_path, 0, 1, out);
	CHECK_EQ_INT(rc, 1);
	CHECK(strstr(out, "--force: flashing anyway\n") != NULL);
	CHECK(strstr(out, "entering bootloader") == NULL);
	fake_daemon_log(log, sizeof(log));
	CHECK_EQ_STR(log, "0c\n01\n0c\n");
	fake_daemon_stop(pid);

	/* A Noctua Edition on a daemon that reports it: the pre-0902 image
	 * is refused even though its product matches through the alias. */
	n = devinfo_reply(buf, "TG-WV-PRO2-FW_20260706_1047", 0xEF, 6);
	pid = fake_daemon_start(RESP_OK, buf, n);
	rc = flash_no_stdin(pre_path, 1, 0, out);
	CHECK_EQ_INT(rc, 1);
	CHECK(strstr(out, "device:  WireView Pro II Noctua Edition (EF06)") != NULL);
	CHECK(strstr(out, "verdict: too old: ") != NULL);
	CHECK(strstr(out, "entering bootloader") == NULL);
	fake_daemon_log(log, sizeof(log));
	CHECK_EQ_STR(log, "0c\n01\n");
	/* ... and the 0902 image goes on to the prompt. */
	rc = flash_no_stdin(newer_path, 0, 0, out);
	CHECK(strstr(out, "verdict: newer: ") != NULL);
	fake_daemon_log(log, sizeof(log));
	CHECK_EQ_STR(log, "0c\n01\n0c\n");
	fake_daemon_stop(pid);

	/* No daemon: the gates cannot run; flash says so and asks. */
	rc = flash_no_stdin(same_path, 0, 0, out);
	CHECK_EQ_INT(rc, 1);
	CHECK(strstr(out, "device:  unknown: wireviewd is not reachable\n") != NULL);
	CHECK(strstr(out, "cannot verify the image against the device") != NULL);
	CHECK(strstr(out, "entering bootloader") == NULL);

	/* The real bundled image against the device's current build. */
	n = devinfo_reply(buf, "TG-WV-PRO2-FW_20260706_1047", 0, -1);
	pid = fake_daemon_start(RESP_OK, buf, n);
	rc = flash_no_stdin(WV_SRCDIR "/firmware/TG-WV-PRO2-FW.hex", 0, 0, out);
	CHECK(strstr(out, "image:   Thermal Grizzly WireView Pro II (EF05), firmware v05, "
		      "build TG-WV-PRO2-FW_20260902_0741\n") != NULL);
	CHECK(strstr(out, "verdict: newer: ") != NULL);
	fake_daemon_log(log, sizeof(log));
	CHECK_EQ_STR(log, "0c\n01\n0c\n");
	fake_daemon_stop(pid);
}

/* ---- config: the daemon settings file ---- */

/* cfg_show(text) as a string. */
static void show_text(const char *text, int show_secret, char *out, size_t cap)
{
	char *buf = NULL;
	size_t len = 0;
	FILE *f = open_memstream(&buf, &len);

	out[0] = '\0';
	if (!f)
		return;
	cfg_show(text, show_secret, f);
	fclose(f);
	snprintf(out, cap, "%s", buf ? buf : "");
	free(buf);
}

/* cfg_rewrite() with vals given as "key=value" strings (NULL-terminated
 * list), compared with want. */
static int rewrite_is(const char *text, const char *const *kv, const char *want)
{
	char vals[CFG_NKEYS][CFG_VALMAX];
	const char *set[CFG_NKEYS] = { 0 };

	for (; *kv; kv++) {
		const char *eq = strchr(*kv, '=');
		char key[32];
		snprintf(key, sizeof(key), "%.*s", (int)(eq - *kv), *kv);
		int k = cfg_key_index(key);
		snprintf(vals[k], sizeof(vals[k]), "%s", eq + 1);
		set[k] = vals[k];
	}
	char *got = cfg_rewrite(text, set);
	int ok = got && strcmp(got, want) == 0;
	if (!ok)
		fprintf(stderr, "cfg_rewrite gave:\n%s\n-- want:\n%s\n", got ? got : "(null)", want);
	free(got);
	return ok;
}

static void test_config_show(void)
{
	char out[1024];

	/* Nothing set: the defaults, in the sample's order. */
	show_text("", 0, out, sizeof(out));
	CHECK_EQ_STR(out, "remote_enabled=0\nport=9876\nbind=\nsecret=\nlog_days=14\n");

	/* Masked unless asked; the effective values as wireviewd reads
	 * them (last line wins, the first non-empty secret, port out of
	 * range ignored, truthy forms); unknown keys after, as they are. */
	static const char text[] =
		"# comment\n\n"
		"zeta = 1\n"
		"remote_enabled=yes\n"
		"port=12000\nport=99999\n"
		"bind = ::1 \n"
		"secret=\nsecret= first \nsecret=second\n"
		"log_days=7\nlog_days=30\n"
		"#commented=x\n"
		"alpha=two words\n";
	show_text(text, 0, out, sizeof(out));
	CHECK_EQ_STR(out, "remote_enabled=1\nport=12000\nbind=::1\nsecret=********\n"
		     "log_days=30\nzeta=1\nalpha=two words\n");
	show_text(text, 1, out, sizeof(out));
	CHECK(strstr(out, "\nsecret=first\n") != NULL);

	/* The bare-line secret of old files, with no trailing newline. */
	show_text("legacy pass", 1, out, sizeof(out));
	CHECK(strstr(out, "\nsecret=legacy pass\n") != NULL);
	show_text("legacy pass", 0, out, sizeof(out));
	CHECK(strstr(out, "\nsecret=********\n") != NULL);

	/* The installed sample: defaults, nothing extra. */
	char sample[4096];
	FILE *f = fopen(WV_SRCDIR "/wireview-config.sample", "r");
	size_t n = f ? fread(sample, 1, sizeof(sample) - 1, f) : 0;
	sample[n] = '\0';
	if (f)
		fclose(f);
	CHECK(n > 0);
	show_text(sample, 1, out, sizeof(out));
	CHECK_EQ_STR(out, "remote_enabled=0\nport=9876\nbind=\nsecret=\nlog_days=14\n");
}

static void test_config_validate(void)
{
	char out[CFG_VALMAX];
	char longsecret[CFG_SECRET_MAX + 2];

	static const struct { const char *v, *norm; } re[] = {
		{ "1", "1" }, { "0", "0" }, { "on", "1" }, { "OFF", "0" },
		{ "true", "1" }, { "False", "0" },
	};
	for (size_t i = 0; i < sizeof(re) / sizeof(re[0]); i++) {
		CHECK_EQ_INT(cfg_validate(CFG_REMOTE, re[i].v, out), 0);
		CHECK_EQ_STR(out, re[i].norm);
	}
	static const char *const re_bad[] = { "", "2", "yes", "enable", "1 " };
	for (size_t i = 0; i < sizeof(re_bad) / sizeof(re_bad[0]); i++)
		QUIET(CHECK_EQ_INT(cfg_validate(CFG_REMOTE, re_bad[i], out), -1));

	CHECK_EQ_INT(cfg_validate(CFG_PORT, "1024", out), 0);
	CHECK_EQ_STR(out, "1024");
	CHECK_EQ_INT(cfg_validate(CFG_PORT, "65535", out), 0);
	CHECK_EQ_INT(cfg_validate(CFG_PORT, "09876", out), 0);
	CHECK_EQ_STR(out, "9876");
	static const char *const port_bad[] = { "", "80", "1023", "65536", "0", "-1",
						"9876x", " 9876", "123456" };
	for (size_t i = 0; i < sizeof(port_bad) / sizeof(port_bad[0]); i++)
		QUIET(CHECK_EQ_INT(cfg_validate(CFG_PORT, port_bad[i], out), -1));

	static const char *const bind_ok[] = { "", "127.0.0.1", "0.0.0.0", "::1", "::",
					       "192.168.1.10", "fe80::1" };
	for (size_t i = 0; i < sizeof(bind_ok) / sizeof(bind_ok[0]); i++) {
		CHECK_EQ_INT(cfg_validate(CFG_BIND, bind_ok[i], out), 0);
		CHECK_EQ_STR(out, bind_ok[i]);
	}
	static const char *const bind_bad[] = { "localhost", "1.2.3.4:80", "[::1]",
						"0.0.0.0.0", " 127.0.0.1", "example.com" };
	for (size_t i = 0; i < sizeof(bind_bad) / sizeof(bind_bad[0]); i++)
		QUIET(CHECK_EQ_INT(cfg_validate(CFG_BIND, bind_bad[i], out), -1));

	CHECK_EQ_INT(cfg_validate(CFG_SECRET, "", out), 0);
	CHECK_EQ_STR(out, "");
	CHECK_EQ_INT(cfg_validate(CFG_SECRET, "two words = fine#", out), 0);
	CHECK_EQ_STR(out, "two words = fine#");
	memset(longsecret, 'x', sizeof(longsecret) - 1);
	longsecret[sizeof(longsecret) - 1] = '\0';
	QUIET(CHECK_EQ_INT(cfg_validate(CFG_SECRET, longsecret, out), -1));
	longsecret[CFG_SECRET_MAX] = '\0';
	CHECK_EQ_INT(cfg_validate(CFG_SECRET, longsecret, out), 0);
	static const char *const secret_bad[] = { "a\nb", "a\rb", "tab\there", " lead",
						  "trail " };
	for (size_t i = 0; i < sizeof(secret_bad) / sizeof(secret_bad[0]); i++)
		QUIET(CHECK_EQ_INT(cfg_validate(CFG_SECRET, secret_bad[i], out), -1));

	CHECK_EQ_INT(cfg_validate(CFG_LOGDAYS, "0", out), 0);
	CHECK_EQ_INT(cfg_validate(CFG_LOGDAYS, "3650", out), 0);
	CHECK_EQ_STR(out, "3650");
	static const char *const days_bad[] = { "", "3651", "-1", "7d", "10000" };
	for (size_t i = 0; i < sizeof(days_bad) / sizeof(days_bad[0]); i++)
		QUIET(CHECK_EQ_INT(cfg_validate(CFG_LOGDAYS, days_bad[i], out), -1));
}

static void test_config_rewrite(void)
{
	static const char sample[] =
		"# header\n"
		"\n"
		"# Open the listener.\n"
		"remote_enabled=0\n"
		"\n"
		"# Listener port.\n"
		"port=9876\n"
		"\n"
		"#bind=\n"
		"\n"
		"# Shared secret.\n"
		"#secret=\n"
		"\n"
		"log_days=14\n";

	/* Active lines replaced in place, commented ones too; the rest of
	 * the file (comments, blank lines, order) unchanged. */
	CHECK(rewrite_is(sample,
			 (const char *const[]){ "remote_enabled=1", "port=19000",
						"secret=pw", NULL },
			 "# header\n\n# Open the listener.\nremote_enabled=1\n\n"
			 "# Listener port.\nport=19000\n\n#bind=\n\n# Shared secret.\n"
			 "secret=pw\n\nlog_days=14\n"));
	CHECK(rewrite_is(sample, (const char *const[]){ "bind=::1", NULL },
			 "# header\n\n# Open the listener.\nremote_enabled=0\n\n"
			 "# Listener port.\nport=9876\n\nbind=::1\n\n# Shared secret.\n"
			 "#secret=\n\nlog_days=14\n"));

	/* Unchanged values: the same text. */
	CHECK(rewrite_is(sample, (const char *const[]){ "port=9876", NULL }, sample));

	/* Missing keys are appended in the sample's order; unknown lines,
	 * other comments and a missing final newline are handled. */
	CHECK(rewrite_is("# mine\nfoo=bar\nremote_enabled=1",
			 (const char *const[]){ "log_days=3", "port=10000", NULL },
			 "# mine\nfoo=bar\nremote_enabled=1\nport=10000\nlog_days=3\n"));
	CHECK(rewrite_is("", (const char *const[]){ "remote_enabled=1", NULL },
			 "remote_enabled=1\n"));

	/* An active line wins over an earlier commented one, and later
	 * active lines of the key go: wireviewd would read them instead. */
	CHECK(rewrite_is("#port=1\nport=2\nx=y\nport=3\n",
			 (const char *const[]){ "port=4000", NULL },
			 "#port=1\nport=4000\nx=y\n"));
	CHECK(rewrite_is("  remote_enabled = 1  \r\nremote_enabled=0\n",
			 (const char *const[]){ "remote_enabled=0", NULL },
			 "remote_enabled=0\n"));

	/* The old bare-line secret is a secret line: replaced, not left to
	 * win over an appended secret=. Other keys leave it alone. */
	CHECK(rewrite_is("legacy-pass\nremote_enabled=1\n",
			 (const char *const[]){ "secret=new", NULL },
			 "secret=new\nremote_enabled=1\n"));
	CHECK(rewrite_is("legacy-pass\n", (const char *const[]){ "port=2000", NULL },
			 "legacy-pass\nport=2000\n"));
	CHECK(rewrite_is("#secret=\nsecret=old\n", (const char *const[]){ "secret=", NULL },
			 "#secret=\nsecret=\n"));

	/* "# bind = x" is a commented key line; a comment that only
	 * mentions a key is not. */
	CHECK(rewrite_is("# the port= setting\n# bind = 10.0.0.1\n",
			 (const char *const[]){ "bind=127.0.0.1", "port=2000", NULL },
			 "# the port= setting\nbind=127.0.0.1\nport=2000\n"));

	/* What it writes reads back as set. */
	char vals[CFG_NKEYS][CFG_VALMAX] = { "1", "12345", "127.0.0.1", "s e c", "0" };
	const char *set[CFG_NKEYS] = { vals[0], vals[1], vals[2], vals[3], vals[4] };
	char *got = cfg_rewrite(sample, set), out[512];
	CHECK(got != NULL);
	if (got) {
		show_text(got, 1, out, sizeof(out));
		CHECK_EQ_STR(out, "remote_enabled=1\nport=12345\nbind=127.0.0.1\n"
			     "secret=s e c\nlog_days=0\n");
		free(got);
	}
}

/* Run "wireviewctl config ARGS..." against path, capturing stdout and
 * stderr; returns the exit status. */
static int run_config(const char *path, char *out, size_t ocap, char *err,
		      size_t ecap, const char *a1, const char *a2, const char *a3)
{
	char *argv[6] = { "wireviewctl", "config", (char *)a1, (char *)a2, (char *)a3, NULL };
	int argc = 2 + (a1 != NULL) + (a1 && a2) + (a1 && a2 && a3);
	char opath[PATH_MAX], epath[PATH_MAX];
	int rc;

	g_config_path = path;
	snprintf(opath, sizeof(opath), "%s/cfg.out", g_tmpdir);
	snprintf(epath, sizeof(epath), "%s/cfg.err", g_tmpdir);
	fflush(stdout);
	fflush(stderr);
	int so = dup(1), se = dup(2);
	int fo = open(opath, O_WRONLY | O_CREAT | O_TRUNC, 0600);
	int fe = open(epath, O_WRONLY | O_CREAT | O_TRUNC, 0600);
	dup2(fo, 1);
	dup2(fe, 2);
	close(fo);
	close(fe);
	rc = cmd_config(argc, argv);
	fflush(stdout);
	fflush(stderr);
	dup2(so, 1);
	dup2(se, 2);
	close(so);
	close(se);
	g_config_path = CONFIG_PATH;

	FILE *f = fopen(opath, "r");
	size_t n = f ? fread(out, 1, ocap - 1, f) : 0;
	out[n] = '\0';
	if (f)
		fclose(f);
	f = fopen(epath, "r");
	n = f ? fread(err, 1, ecap - 1, f) : 0;
	err[n] = '\0';
	if (f)
		fclose(f);
	return rc;
}

static void test_cmd_config(void)
{
	char path[PATH_MAX], out[2048], err[2048], text[1024];
	struct stat st;
	int rc;

	snprintf(path, sizeof(path), "%s/wv-config", g_tmpdir);
	snprintf(g_sock_path, sizeof(g_sock_path), "%s/no-daemon.sock", g_tmpdir);

	/* No file: the defaults, with a note. */
	unlink(path);
	rc = run_config(path, out, sizeof(out), err, sizeof(err), NULL, NULL, NULL);
	CHECK_EQ_INT(rc, 0);
	CHECK_EQ_STR(out, "remote_enabled=0\nport=9876\nbind=\nsecret=\nlog_days=14\n");
	CHECK(strstr(err, "does not exist") != NULL);

	/* set: written in place (mode kept), then the reload finds no
	 * daemon, which is fine: exit 0 and a note. */
	static const char before[] = "# keep me\nremote_enabled=0\n#secret=\n";
	write_file("wv-config", before, strlen(before));
	CHECK_EQ_INT(chmod(path, 0640), 0);
	stat(path, &st);
	ino_t ino = st.st_ino;
	rc = run_config(path, out, sizeof(out), err, sizeof(err), "set",
			"remote_enabled=on", "secret=hunter2");
	CHECK_EQ_INT(rc, 0);
	CHECK(strstr(out, "wireviewd is not running: the change applies when it starts") != NULL);
	FILE *f = fopen(path, "r");
	size_t n = f ? fread(text, 1, sizeof(text) - 1, f) : 0;
	text[n] = '\0';
	if (f)
		fclose(f);
	CHECK_EQ_STR(text, "# keep me\nremote_enabled=1\nsecret=hunter2\n");
	CHECK_EQ_INT(stat(path, &st), 0);
	CHECK_EQ_INT(st.st_mode & 07777, 0640);
	CHECK_EQ_INT(st.st_ino, ino);

	/* show masks the secret, --show-secret does not. */
	rc = run_config(path, out, sizeof(out), err, sizeof(err), "show", NULL, NULL);
	CHECK_EQ_INT(rc, 0);
	CHECK_EQ_STR(out, "remote_enabled=1\nport=9876\nbind=\nsecret=********\nlog_days=14\n");
	rc = run_config(path, out, sizeof(out), err, sizeof(err), "--show-secret", NULL, NULL);
	CHECK_EQ_INT(rc, 0);
	CHECK(strstr(out, "\nsecret=hunter2\n") != NULL);
	rc = run_config(path, out, sizeof(out), err, sizeof(err), "show", "--show-secret", NULL);
	CHECK(strstr(out, "\nsecret=hunter2\n") != NULL);

	/* Invalid: exit 2 and nothing written, even with a valid pair
	 * before it. */
	static const char *const bad[] = { "port=80", "bind=localhost", "nokey=1",
					   "remote_enabled", "log_days=9999",
					   "remote_enabled=maybe" };
	for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
		rc = run_config(path, out, sizeof(out), err, sizeof(err), "set",
				"log_days=1", bad[i]);
		CHECK_EQ_INT(rc, 2);
		CHECK(err[0] != '\0');
	}
	rc = run_config(path, out, sizeof(out), err, sizeof(err), "set", NULL, NULL);
	CHECK_EQ_INT(rc, 2);
	f = fopen(path, "r");
	n = f ? fread(text, 1, sizeof(text) - 1, f) : 0;
	text[n] = '\0';
	if (f)
		fclose(f);
	CHECK_EQ_STR(text, "# keep me\nremote_enabled=1\nsecret=hunter2\n");

	/* Not writable (or readable): the wireview group hint, exit 1. Root
	 * can write anyway, so this needs an ordinary user. */
	if (geteuid() != 0) {
		chmod(path, 0444);
		rc = run_config(path, out, sizeof(out), err, sizeof(err), "set", "port=2000", NULL);
		CHECK_EQ_INT(rc, 1);
		CHECK(strstr(err, "Permission denied") != NULL);
		CHECK(strstr(err, "'wireview' group") != NULL);
		/* The hint depends on the test user: join the group, or (already
		 * a member) the directory still has the pre-1.8 permissions. */
		CHECK(strstr(err, "log out and back in") != NULL ||
		      strstr(err, "older install") != NULL);
		chmod(path, 0);
		rc = run_config(path, out, sizeof(out), err, sizeof(err), "show", NULL, NULL);
		CHECK_EQ_INT(rc, 1);
		CHECK(strstr(err, "'wireview' group") != NULL);
		chmod(path, 0640);
	}

	/* reload alone with no daemon is an error (nothing was written). */
	rc = run_config(path, out, sizeof(out), err, sizeof(err), "reload", NULL, NULL);
	CHECK_EQ_INT(rc, 1);
	CHECK(strstr(err, "Is wireviewd running?") != NULL);

	/* A daemon from before 0x0B answers status 1 with no text. */
	pid_t pid = fake_daemon_start(RESP_OK, NULL, 0);
	CHECK(pid > 0);
	rc = run_config(path, out, sizeof(out), err, sizeof(err), "reload", NULL, NULL);
	CHECK_EQ_INT(rc, 1);
	CHECK(strstr(err, "cannot reload its settings") != NULL);
	CHECK(strstr(err, "systemctl restart wireviewd") != NULL);
	fake_daemon_stop(pid);

	/* Unknown subcommand; --host refuses. */
	rc = run_config(path, out, sizeof(out), err, sizeof(err), "edit", NULL, NULL);
	CHECK_EQ_INT(rc, 1);
	g_host = "192.0.2.1";
	rc = run_config(path, out, sizeof(out), err, sizeof(err), "show", NULL, NULL);
	g_host = NULL;
	CHECK_EQ_INT(rc, 1);
	CHECK(strstr(err, "local only") != NULL);

	unlink(path);
	snprintf(g_sock_path, sizeof(g_sock_path), "/nonexistent/wireviewd.sock");
}

/* ---- several devices: LIST_DEVICES, --device, every local hwmon ---- */

/* A LIST_DEVICES record as wireviewd writes it. */
static void list_rec(uint8_t *r, uint8_t uid0, int index, int state, int flags,
		     uint8_t product, const char *serial, const char *tty,
		     const char *usb, const char *build)
{
	memset(r, 0, 160);
	for (int i = 0; i < 12; i++)
		r[i] = (uint8_t)(uid0 + i);
	r[12] = (uint8_t)index;
	r[13] = (uint8_t)state;
	r[14] = 0xEF;
	r[15] = product;
	r[16] = 7;
	r[17] = 2;
	r[18] = (uint8_t)flags;
	memcpy(r + 20, serial, strlen(serial));
	memcpy(r + 36, tty, strlen(tty));
	memcpy(r + 100, usb, strlen(usb));
	memcpy(r + 116, build, strlen(build));
}

static void test_device_list(void)
{
	uint8_t buf[3 + 3 * 168];
	struct wv_listdev l[4];

	/* Three records; a later format may grow them (rec_size 168 here). */
	buf[0] = 1;
	buf[1] = 3;
	buf[2] = 168;
	list_rec(buf + 3, 0xC0, 0, 0, 1 | 4, 6, "20A036A64E46", "/dev/ttyACM0", "3-4", "B0");
	list_rec(buf + 3 + 168, 0xB0, 1, 1, 4, 5, "205B38A53245",
		 "/dev/serial/by-id/usb-STMicroelectronics_STM32_Virtual_ComPort_", "3-6", "B1");
	list_rec(buf + 3 + 336, 0xD0, 2, 2, 0, 5, "", "/dev/ttyACM2", "", "");
	memset(buf + 3 + 160, 0xEE, 8);		/* unknown appended bytes */
	CHECK_EQ_INT(parse_device_list(buf, sizeof(buf), l, 4), 3);
	CHECK_EQ_STR(l[0].uid_hex, "C0C1C2C3C4C5C6C7C8C9CACB");
	CHECK(l[0].index == 0 && l[0].state == 0 && l[0].flags == 5 && l[0].product == 6);
	CHECK_EQ_STR(l[0].usb_serial, "20A036A64E46");
	CHECK_EQ_STR(l[0].tty, "/dev/ttyACM0");
	CHECK_EQ_STR(l[0].usb_path, "3-4");
	CHECK_EQ_STR(l[0].build, "B0");
	CHECK(l[1].index == 1 && l[1].state == 1 && l[1].product == 5);
	CHECK_EQ_STR(l[1].usb_path, "3-6");
	CHECK_EQ_STR(l[1].tty, "/dev/serial/by-id/usb-STMicroelectronics_STM32_Virtual_ComPort_");
	CHECK_EQ_STR(l[2].usb_serial, "");
	CHECK_EQ_INT(parse_device_list(buf, sizeof(buf), l, 2), 2);	/* capped */
	CHECK_EQ_INT(parse_device_list(buf, sizeof(buf) - 1, l, 4), -1);	/* short */
	buf[0] = 2;
	CHECK_EQ_INT(parse_device_list(buf, sizeof(buf), l, 4), -1);	/* format */
	buf[0] = 1;
	CHECK_EQ_INT(parse_device_list(buf, 2, l, 4), -1);
	parse_device_list(buf, sizeof(buf), l, 4);

	/* --device: index, UID or USB serial in full or by their end. */
	CHECK_EQ_INT(match_device("0", l, 3), 0);
	CHECK_EQ_INT(match_device("1", l, 3), 1);
	CHECK_EQ_INT(match_device("7", l, 3), -1);
	CHECK_EQ_INT(match_device("c0c1c2c3c4c5c6c7c8c9cacb", l, 3), 0);
	CHECK_EQ_INT(match_device("205B38A53245", l, 3), 1);
	CHECK_EQ_INT(match_device("4e46", l, 3), 0);
	CHECK_EQ_INT(match_device("3245", l, 3), 1);
	CHECK_EQ_INT(match_device("CACB", l, 3), 0);
	CHECK_EQ_INT(match_device("D9DADB", l, 3), 2);
	CHECK_EQ_INT(match_device("ab", l, 3), -1);	/* too short to be an end */
	CHECK_EQ_INT(match_device("XYZ", l, 3), -1);
	/* An end two devices share is ambiguous. */
	snprintf(l[2].usb_serial, sizeof(l[2].usb_serial), "99994E46");
	CHECK_EQ_INT(match_device("4E46", l, 3), -2);
	CHECK_EQ_INT(match_device("20A036A64E46", l, 3), 0);	/* in full: fine */

	/* The table names state, edition and the primary. */
	static char out[4096];
	CAPTURE(out, print_device_list(stdout, l, 3));
	CHECK(strstr(out, "IDX STATE") == out);
	CHECK(strstr(out, "\n0   connected   20A036A64E46 C0C1C2C3C4C5C6C7C8C9CACB "
		     "WireView Pro II Noctua Edition") != NULL);
	CHECK(strstr(out, "(primary)\n1   handed over ") != NULL);
	CHECK(strstr(out, "\n2   gone ") != NULL);

	/* An older daemon (RESP_ERROR to LIST): SOCK_OLD; no daemon at all. */
	uint8_t dummy[1] = { 0 };
	pid_t pid = fake_daemon_start(RESP_OK, dummy, 0);
	CHECK_EQ_INT(list_devices(l, 4, 1), SOCK_OLD);
	g_device = "1";
	QUIET(CHECK_EQ_INT(resolve_device(), 1));
	CHECK(!g_sel_set);
	g_device = NULL;
	/* require_target lets an old daemon's single device through. */
	CHECK_EQ_INT(require_target("screen"), 0);
	fake_daemon_stop(pid);
	snprintf(g_sock_path, sizeof(g_sock_path), "/nonexistent/wireviewd.sock");
	CHECK_EQ_INT(list_devices(l, 4, 1), SOCK_NODAEMON);
}

/* A second fake hwmon directory beside g_hwmon, for device 2. */
static void test_local_multi(void)
{
	char d2[PATH_MAX], env[2 * PATH_MAX + 2], path[PATH_MAX];
	static char out[32768];
	static struct wv_snap all[WV_MAXDEV];
	char *argv_json[] = { "wireviewctl", "sensors", "--json", NULL };
	char *argv_plain[] = { "wireviewctl", "sensors", NULL };
	int rc = -1;

	sysfs_populate();
	snprintf(d2, sizeof(d2), "%s/hwmon8", g_tmpdir);
	snprintf(path, sizeof(path), "rm -rf %s && cp -r %s %s", d2, g_hwmon, d2);
	CHECK_EQ_INT(system(path), 0);
	/* Their identities, as a 1.9.0 module publishes them. */
	snprintf(path, sizeof(path), "%s/uid", g_hwmon);
	FILE *f = fopen(path, "w"); fputs("AAAAAAAAAAAAAAAAAAAA1111\n", f); fclose(f);
	snprintf(path, sizeof(path), "%s/uid", d2);
	f = fopen(path, "w"); fputs("BBBBBBBBBBBBBBBBBBBB2222\n", f); fclose(f);
	snprintf(path, sizeof(path), "%s/in0_input", d2);
	f = fopen(path, "w"); fputs("11111\n", f); fclose(f);

	snprintf(env, sizeof(env), "%s:%s", g_hwmon, d2);
	setenv("WIREVIEW_HWMON_PATH", env, 1);
	char dirs[4][PATH_MAX];
	CHECK_EQ_INT(find_hwmon_paths(dirs, 4), 2);
	CHECK_EQ_INT(find_hwmon_paths(dirs, 1), 1);
	CHECK_EQ_INT(read_local_all(all, WV_MAXDEV), 2);
	CHECK_EQ_STR(all[0].uid, "AAAAAAAAAAAAAAAAAAAA1111");
	CHECK_EQ_STR(all[1].uid, "BBBBBBBBBBBBBBBBBBBB2222");
	CHECK_EQ_STR(all[0].source, "local 1111");
	CHECK_EQ_INT(all[1].in_mv[0], 11111);

	/* Plain: a header per device; JSON: one document with both. */
	CAPTURE(out, rc = cmd_sensors(2, argv_plain));
	CHECK_EQ_INT(rc, 0);
	CHECK(strncmp(out, "device: 0 AAAAAAAAAAAAAAAAAAAA1111 ", 35) == 0);
	CHECK(strstr(out, "\n\ndevice: 0 BBBBBBBBBBBBBBBBBBBB2222 ") != NULL);
	CHECK(strstr(out, "pin1_voltage_mv: 11111\n") != NULL);
	CAPTURE(out, rc = cmd_sensors(3, argv_json));
	CHECK_EQ_INT(rc, 0);
	CHECK(strstr(out, "\"id\":\"AAAAAAAAAAAAAAAAAAAA1111\"") != NULL);
	CHECK(strstr(out, "},{\"id\":\"BBBBBBBBBBBBBBBBBBBB2222\"") != NULL);

	/* --device picks one: sensors shows only it, as it always did. */
	g_sel_set = 1;
	memset(g_sel_uid, 0xBB, 10);
	g_sel_uid[10] = 0x22;
	g_sel_uid[11] = 0x22;
	CAPTURE(out, rc = cmd_sensors(2, argv_plain));
	CHECK_EQ_INT(rc, 0);
	CHECK(strncmp(out, "pin1_voltage_mv: 11111\n", 23) == 0);
	CHECK(strstr(out, "device:") == NULL);
	struct wv_snap one;
	CHECK_EQ_INT(read_local(&one), 0);
	CHECK_EQ_STR(one.source, "local");
	memset(g_sel_uid, 0xCC, 12);
	CHECK_EQ_INT(read_local(&one), -1);
	g_sel_set = 0;

	/* No --device: read_local is the first by instance. */
	CHECK_EQ_INT(read_local(&one), 0);
	CHECK_EQ_STR(one.uid, "AAAAAAAAAAAAAAAAAAAA1111");

	snprintf(path, sizeof(path), "%s/uid", g_hwmon);
	unlink(path);
	snprintf(path, sizeof(path), "rm -rf %s", d2);
	CHECK_EQ_INT(system(path), 0);
	setenv("WIREVIEW_HWMON_PATH", g_hwmon, 1);
}

/* sensors --format: fields, decimals, braces, absent values, bad fields;
 * and snap_from_frame(), the module's view of a raw frame. */
static void test_format(void)
{
	struct wv_port port;
	struct wv_frame f;
	struct wv_snap s;
	char out[256];
	const char *bad = NULL;

	memset(&port, 0, sizeof(port));
	port.vendor = WV_VENDOR_TG;
	port.product = WV_PRODUCT_NOCTUA;
	port.fw = 5;
	snprintf(port.uid_hex, sizeof(port.uid_hex), "%s", "610069000B50464E45363720");
	memset(&f, 0, sizeof(f));
	for (int i = 0; i < 6; i++) {
		f.pins[i].voltage = 12000;
		f.pins[i].current = 1000 + 100 * i;	/* pin 6: 1.5 A */
	}
	f.ts[0] = 355;		/* 35.5 C */
	f.ts[1] = 400;
	f.ts[2] = 2001;		/* absent */
	f.ts[3] = -401;		/* absent */
	f.avg_voltage = 12000;
	f.vdd = 3300;
	f.total_current = 7500;
	f.fan_duty = 42;
	f.hpwr_cap = 2;		/* 300 W */
	snap_from_frame(&port, &f, 0x0004, 0x0001, &s);

	CHECK_EQ_INT(s.power_uw[0], 12000LL * 7500);
	CHECK_EQ_INT(s.power_uw[6], 12000LL * 1500);
	CHECK_EQ_INT(s.temp_mc[0], 35500);
	CHECK_EQ_INT(s.have_temp, 0x3);
	CHECK_EQ_INT(s.psu_cap_w, 300);
	CHECK_EQ_STR(s.name, "WireView Pro II Noctua Edition");
	CHECK_EQ_STR(s.hwrev, "EF06");
	CHECK_EQ_INT(s.alarm[10], 1);		/* curr7: over-current (bit 2) */
	CHECK_EQ_INT(s.alarm[4], 0);		/* curr1: bits 3 and 5 only */
	CHECK_EQ_INT(s.alarm[0], 0);

	CHECK_EQ_INT(format_snap("{total_power_w:0} W, {max_pin_current_a} A max", &s,
				 out, sizeof(out), &bad), 0);
	CHECK_EQ_STR(out, "90 W, 1.50 A max");
	CHECK_EQ_INT(format_snap("{total_power_w} {pin6_power_w:2} {avg_voltage_v:1}",
				 &s, out, sizeof(out), &bad), 0);
	CHECK_EQ_STR(out, "90.0 18.00 12.0");
	CHECK_EQ_INT(format_snap("{temp_onboard_in_c}C/{temp_external1_c}/{energy_wh}",
				 &s, out, sizeof(out), &bad), 0);
	CHECK_EQ_STR(out, "35.5C/-/-");
	CHECK_EQ_INT(format_snap("{{{fan_duty}}}% {fault_status} {psu_cap_w}", &s,
				 out, sizeof(out), &bad), 0);
	CHECK_EQ_STR(out, "{42}% 4 300");
	CHECK_EQ_INT(format_snap("", &s, out, sizeof(out), &bad), 0);
	CHECK_EQ_STR(out, "");

	/* Energy from the module or a remote daemon. */
	s.energy_uj = 7200000000LL;		/* 2 Wh */
	s.have_energy = 1;
	CHECK_EQ_INT(format_snap("{energy_wh} {energy_j}", &s, out, sizeof(out), &bad), 0);
	CHECK_EQ_STR(out, "2.00 7200");

	/* Truncated, never overrun. */
	CHECK_EQ_INT(format_snap("abcdefgh {total_power_w}", &s, out, 8, &bad), 0);
	CHECK_EQ_STR(out, "abcdefg");

	static const char *const bad_fmts[] = {
		"{nope}", "{total_power_w", "{total_power_w:7}", "{total_power_w:}",
		"{total_power_w:12}", "{}", "x {TOTAL_POWER_W}",
	};
	for (size_t i = 0; i < sizeof(bad_fmts) / sizeof(bad_fmts[0]); i++) {
		bad = NULL;
		CHECK_EQ_INT(format_snap(bad_fmts[i], &s, out, sizeof(out), &bad), -1);
		CHECK(bad != NULL && *bad == '{');
		int rc;
		QUIET(rc = format_check(bad_fmts[i]));
		CHECK_EQ_INT(rc, 1);
	}
	CHECK_EQ_INT(format_check("{total_power_w:0} W"), 0);
}

/* write_atomic() replaces the file whole and leaves no temp file. */
static void test_write_atomic(void)
{
	char path[PATH_MAX], buf[64];
	FILE *fp;
	size_t n;

	snprintf(path, sizeof(path), "%s/atomic", g_tmpdir);
	CHECK_EQ_INT(write_atomic(path, "first\n", 6), 0);
	CHECK_EQ_INT(write_atomic(path, "2\n", 2), 0);
	fp = fopen(path, "r");
	CHECK(fp != NULL);
	if (fp) {
		n = fread(buf, 1, sizeof(buf) - 1, fp);
		buf[n] = '\0';
		fclose(fp);
		CHECK_EQ_STR(buf, "2\n");
	}
	struct stat st;
	CHECK_EQ_INT(stat(path, &st), 0);
	CHECK_EQ_INT(st.st_mode & 0777, 0644);
	CHECK_EQ_INT(write_atomic(path, "", 0), 0);
	CHECK_EQ_INT(stat(path, &st), 0);
	CHECK_EQ_INT(st.st_size, 0);

	DIR *d = opendir(g_tmpdir);
	struct dirent *e;
	int left = 0;
	while (d && (e = readdir(d)))
		left += strncmp(e->d_name, "atomic.", 7) == 0;
	if (d)
		closedir(d);
	CHECK_EQ_INT(left, 0);

	snprintf(path, sizeof(path), "%s/no-such-dir/atomic", g_tmpdir);
	CHECK_EQ_INT(write_atomic(path, "x", 1), -1);
}

/* Put a fake dfu-util first on PATH: "-l" prints list, a flash logs its
 * arguments to dfu-args and reports success. Returns 0 when it is in place. */
static int fake_dfu_util(const char *list)
{
	char script[2 * PATH_MAX], path[PATH_MAX];

	write_file("dfu-list", list, strlen(list));
	snprintf(script, sizeof(script),
		 "#!/bin/sh\n"
		 "case \"$1\" in\n"
		 "--version) exit 0;;\n"
		 "-l) exec cat '%s/dfu-list';;\n"
		 "esac\n"
		 "echo \"$*\" > '%s/dfu-args'\n"
		 "echo 'File downloaded successfully'\n", g_tmpdir, g_tmpdir);
	snprintf(path, sizeof(path), "%s", write_file("dfu-util", script, strlen(script)));
	return chmod(path, 0755);
}

/* Without the daemon the target's USB port is not known. One bootloader is
 * still one device, however many alt settings dfu-util lists for it, and
 * dfu-util is pointed at its port so it ignores other DFU devices. */
#define DFU_ALT(id, port, alt)							\
	"Found DFU: [" id "] ver=0200, devnum=9, cfg=1, intf=0, path=\"" port	\
	"\", alt=" alt ", name=\"x\", serial=\"TEST\"\n"
#define DFU_STM32(port)	\
	DFU_ALT("0483:df11", port, "3") DFU_ALT("0483:df11", port, "2")	\
	DFU_ALT("0483:df11", port, "1") DFU_ALT("0483:df11", port, "0")

static void test_flash_no_daemon_dfu(void)
{
	static char out[16384], image[PATH_MAX];
	char path[PATH_MAX], args[512] = "";
	const char *old = getenv("PATH");
	char *saved = strdup(old ? old : "/usr/bin:/bin");
	FILE *fp;

	if (fake_dfu_util(DFU_ALT("1a6e:089a", "1-2", "0") DFU_STM32("1-4")) != 0) {
		CHECK(!"could not create the fake dfu-util");
		free(saved);
		return;
	}
	snprintf(path, sizeof(path), "%s:%s", g_tmpdir, saved);
	setenv("PATH", path, 1);

	CHECK_EQ_INT(dfu_devices(NULL), 1);
	CHECK_EQ_INT(dfu_devices("1-4"), 1);
	CHECK_EQ_INT(dfu_devices("1-2"), 0);

	write_gate_image(image, "dfu-image.hex", 0xEF, 5, 5, "TG-WV-PRO2-FW_20260902_0741");
	CHECK_EQ_INT(flash_no_stdin(image, 1, 0, out), 0);
	snprintf(path, sizeof(path), "%s/dfu-args", g_tmpdir);
	fp = fopen(path, "r");
	CHECK(fp != NULL);
	if (fp) {
		CHECK(fgets(args, sizeof(args), fp) != NULL);
		fclose(fp);
	}
	CHECK(strstr(args, "-p 1-4 ") != NULL);
	unlink(path);

	/* Two STM32 bootloaders are still refused, before anything is written. */
	fake_dfu_util(DFU_STM32("1-4") DFU_STM32("1-5"));
	CHECK_EQ_INT(dfu_devices(NULL), 2);
	CHECK_EQ_INT(flash_no_stdin(image, 1, 0, out), 1);
	CHECK(access(path, F_OK) != 0);

	setenv("PATH", saved, 1);
	free(saved);
}

int main(void)
{
	if (!mkdtemp(g_tmpdir)) {
		perror("mkdtemp");
		return 1;
	}

	test_load_firmware_handwritten();
	test_load_firmware_bundled();
	test_load_firmware_buildstruct();
	test_load_firmware_errors();
	test_ct_str_equal();
	test_parse_fault_mask();
	test_parse_remote();
	test_parse_remote_tricky();
	test_remote_absent_fields();
	test_read_local();
	test_device_list();
	test_local_multi();
	test_sensors_output();
	test_format();
	test_write_atomic();
	test_parse_device_info();
	test_device_edition();
	test_parse_build_time();
	test_fw_compare();
	test_fw_product_alias();
	test_flash_verdict();
	test_flash_check();
	test_cmd_flash_gates();
	test_flash_no_daemon_dfu();
	test_config_show();
	test_config_validate();
	test_config_rewrite();
	test_cmd_config();

	char cmd[PATH_MAX + 16];
	snprintf(cmd, sizeof(cmd), "rm -rf '%s'", g_tmpdir);
	if (system(cmd) != 0)
		fprintf(stderr, "warning: could not remove %s\n", g_tmpdir);

	return check_summary("test_wireviewctl");
}
