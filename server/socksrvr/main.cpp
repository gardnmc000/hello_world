#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <errno.h>
#include <string.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netdb.h>
#include <arpa/inet.h>
#include <sys/wait.h>
#include <signal.h>
#include <time.h>
#include <ctype.h>
#include <stdint.h>
#include <strings.h>
#include <sys/stat.h>
#include <openssl/evp.h>


//#define SOCK_PORT "3492"  // the port users will be connecting to
#define SOCK_PORT "3590"  // the port users will be connecting to
#define BACKLOG 3   // how many pending connections queue will hold
#define BLOCKLEN 1024 	// Length of chunk in bytes

/*   Prototypes  */

int storeblock(char * filename, char * block, int blocksize);

#define CLIP_NAME_LEN 22
#define FLAC_NAME_LEN 23

/*  The name comes from the network, so it must be exactly a clip name:
 *    D (or E, for a name moved on after a clash), 6 lowercase hex digits from the MAC,
 *    11 timestamp digits (yy ddd hh mm ss), then ".wav". That is always 22 bytes.
 *    From firmware 1.7.0, ".flac" instead: 23 bytes, read as the 22 bytes every name
 *    has, then one more when they end ".fla". A status report is "S...txt", 22 bytes.
 *
 *  TEMPORARY: names starting "D_" come from units still on the old firmware
 *  (D_4c30), whose 24-byte names arrive cut to 22. They are accepted as before,
 *  as long as they are plain file names. Remove this once D_4c30 is updated.  */
static bool valid_clip_name(const char *name, int length)
{
	if (length == FLAC_NAME_LEN) {
		if (name[0] != 'D' && name[0] != 'E') {
			return false;
		}
	} else if (length != CLIP_NAME_LEN) {
		return false;
	}
	if (name[0] == 'D' && name[1] == '_') {
		for (int i = 0; i < length; i++) {
			unsigned char c = (unsigned char) name[i];
			if (!(isalnum(c) || c == '_' || c == '.' || c == '-')) {
				return false;
			}
		}
		return true;
	}
	bool report = name[0] == 'S';
	if (name[0] != 'D' && name[0] != 'E' && !report) {
		return false;
	}
	for (int i = 1; i <= 6; i++) {
		if (!isdigit((unsigned char) name[i]) && !(name[i] >= 'a' && name[i] <= 'f')) {
			return false;
		}
	}
	for (int i = 7; i <= 17; i++) {
		if (!isdigit((unsigned char) name[i])) {
			return false;
		}
	}
	if (length == FLAC_NAME_LEN) {
		return memcmp(name + 18, ".flac", 5) == 0;
	}
	return memcmp(name + 18, report ? ".txt" : ".wav", 4) == 0;
}

static bool is_report_name(const char *name);

static bool is_flac_name(const char *name)
{
	return strlen(name) == FLAC_NAME_LEN;
}

/*  Whether an upload arrived whole, from its contents:
 *    .flac   the size the unit sent ahead of the data (1.7.0 on)
 *    .wav    the size in its RIFF header (8 bytes more than the RIFF chunk size)
 *    .txt    no size to go by: whole if the unit closed the connection normally  */
static bool upload_complete(const char *name, const char *path, long received,
                            long expected, bool closed_normally)
{
	if (is_flac_name(name)) {
		return expected > 0 && received == expected;
	}
	if (is_report_name(name)) {
		return closed_normally;
	}
	unsigned char header[8];
	FILE *f = fopen(path, "rb");
	bool ok = false;
	if (f != NULL) {
		if (fread(header, 1, 8, f) == 8 && memcmp(header, "RIFF", 4) == 0) {
			long riff = (long) header[4] | ((long) header[5] << 8) |
			            ((long) header[6] << 16) | ((long) header[7] << 24);
			ok = riff + 8 == received;
		}
		fclose(f);
	}
	return ok;
}

/*  Status reports (firmware 1.5.2 on): "S" + the same id and timestamp as a clip +
 *  ".txt", sent through the clip upload on every connection; see release.sh report.  */
static bool is_report_name(const char *name)
{
	return name[0] == 'S';
}

/*  Uploads are stored per unit:
 *    $BW_CLIPS_DIR/<id>/<clip>.wav or .flac    (default ~/clips)
 *    $BW_CLIPS_DIR/<id>/reports/<report>.txt
 *  The id is the 6 hex digits after the first letter of a checked name, or, for the
 *  old "D_xxxx_..." names (D_4c30), the 4 characters after "D_". Folders are made
 *  as needed, so a new unit gets its own the first time it sends anything.         */
static bool upload_path(const char *name, char *out, size_t size)
{
	char id[8] = {0};
	if (name[0] == 'D' && name[1] == '_') {
		memcpy(id, name + 2, 4);
	} else {
		memcpy(id, name + 1, 6);
	}
	for (size_t i = 0; id[i] != '\0'; i++) {
		if (!isalnum((unsigned char) id[i])) {
			return false;
		}
	}

	char base[400];
	const char *dir = getenv("BW_CLIPS_DIR");
	if (dir != NULL && dir[0] != '\0') {
		snprintf(base, sizeof(base), "%s", dir);
	} else {
		const char *home = getenv("HOME");
		snprintf(base, sizeof(base), "%s/clips", home != NULL ? home : ".");
	}
	mkdir(base, 0755);
	int n = snprintf(out, size, "%s/%s", base, id);
	mkdir(out, 0755);
	if (is_report_name(name)) {
		n = snprintf(out, size, "%s/%s/reports", base, id);
		mkdir(out, 0755);
		n = snprintf(out, size, "%s/%s/reports/%s", base, id, name);
	} else {
		n = snprintf(out, size, "%s/%s/%s", base, id, name);
	}
	return n > 0 && (size_t) n < size;
}


/* ------------------------------------------------------------------------------
 *  Firmware check and download (OTA phase 2; see docs/ota-phase2-design.md)
 *
 *  unit -> server   signature (8)   19 57 55 aa c0 03 f0 1f
 *  unit -> server   HELLO (64)      "FWH1", id[8], version[32], battery mV (u16),
 *                                   flags (u16: bit 0 on trial, bits 8-15 reset reason),
 *                                   rolled-back version[16]
 *                   FWH2 (72)       as FWH1 with "FWH2", then settings CRC (u32), refused (u8), 3 reserved
 *                   FWH3 (120)      firmware 1.5.1 only (1.5.2 went back to FWH2 and sends the network
 *                                   in its status report); remove once no unit runs 1.5.1.
 *                                   As FWH2 with "FWH3", and the mobile network found at registration:
 *                                   byte 69 signal (AT+CSQ rssi, 0-31, 99 unknown), 70-71 reserved,
 *                                   operator[20] (AT+COPS?), network code[8] (MCC+MNC), radio[20]
 *                                   (technology and band, from AT+QNWINFO)
 *  server -> unit   (FWH2, FWH3)    "CFG0" (current, or no config.cfg) | "CFG1", length (u16), text
 *  server -> unit   OFFER (72)      "NONE" | "OFFR", version[32], size (u32), sha256[32]
 *  unit -> server   GET (8)         "GET1", offset (u32)
 *  server -> unit   image bytes from offset to the end, then close
 *
 *  All integers are little-endian; strings are NUL-padded.
 *  Firmware lives in $BW_FIRMWARE_DIR (default ~/firmware):
 *    bird_watch.bin   the signed image on offer
 *    devices.txt      optional rollout list: only these ids are offered it
 *    config.cfg       settings for every unit (key=value), sent to FWH2 units
 *    config-<id>.cfg  optional: that unit's settings instead (config.cfg plus its overrides)
 *    status/<id>      the latest HELLO from each unit
 * ------------------------------------------------------------------------------ */

static const unsigned char fw_signature[8] = {0x19, 0x57, 0x55, 0xaa, 0xc0, 0x03, 0xf0, 0x1f};

#define FW_HELLO_LEN   64
#define FW_OFFER_LEN   72
#define FW_GET_LEN     8
#define FW_MAX_IMAGE   (3 * 1024 * 1024)        /*  One app partition  */
#define FW_DESC_OFFSET 32                       /*  esp_app_desc_t, after the image and segment headers  */
#define FW_DESC_MAGIC  0xABCD5432u

static bool recv_exact(int fd, void *buf, size_t len)
{
	size_t got = 0;
	while (got < len) {
		ssize_t n = recv(fd, (char *) buf + got, len - got, 0);
		if (n <= 0) {
			return false;
		}
		got += (size_t) n;
	}
	return true;
}

static bool send_all(int fd, const void *buf, size_t len)
{
	size_t sent = 0;
	while (sent < len) {
		ssize_t n = send(fd, (const char *) buf + sent, len - sent, 0);
		if (n <= 0) {
			return false;
		}
		sent += (size_t) n;
	}
	return true;
}

static uint16_t get_u16(const unsigned char *p) { return (uint16_t) (p[0] | (p[1] << 8)); }
static uint32_t get_u32(const unsigned char *p) { return (uint32_t) p[0] | ((uint32_t) p[1] << 8) | ((uint32_t) p[2] << 16) | ((uint32_t) p[3] << 24); }
static void put_u32(unsigned char *p, uint32_t v) { p[0] = v & 0xff; p[1] = (v >> 8) & 0xff; p[2] = (v >> 16) & 0xff; p[3] = (v >> 24) & 0xff; }

/*  Copies a NUL-padded field, making sure the result is terminated and printable  */
static void copy_field(char *out, size_t out_size, const unsigned char *in, size_t in_len)
{
	size_t i;
	for (i = 0; i < in_len && i + 1 < out_size && in[i] != '\0'; i++) {
		out[i] = isprint(in[i]) ? (char) in[i] : '?';
	}
	out[i] = '\0';
}

/*  The id becomes a file name, so it must be 1 to 8 letters or digits  */
static bool valid_device_id(const char *id)
{
	size_t len = strlen(id);
	if (len == 0 || len > 8) {
		return false;
	}
	for (size_t i = 0; i < len; i++) {
		if (!isalnum((unsigned char) id[i])) {
			return false;
		}
	}
	return true;
}

static void firmware_dir(char *out, size_t size)
{
	const char *dir = getenv("BW_FIRMWARE_DIR");
	if (dir != NULL && dir[0] != '\0') {
		snprintf(out, size, "%s", dir);
	} else {
		const char *home = getenv("HOME");
		snprintf(out, size, "%s/firmware", home != NULL ? home : ".");
	}
}

/*  No devices.txt means every unit is offered the image  */
static bool in_rollout(const char *dir, const char *id)
{
	char path[512];
	snprintf(path, sizeof(path), "%s/devices.txt", dir);
	FILE *f = fopen(path, "r");
	if (f == NULL) {
		return true;
	}
	char line[128];
	bool found = false;
	while (!found && fgets(line, sizeof(line), f) != NULL) {
		char *p = line;
		while (isspace((unsigned char) *p)) p++;
		if (*p == '#') continue;
		char *end = p;
		while (*end != '\0' && !isspace((unsigned char) *end) && *end != '#') end++;
		*end = '\0';
		found = strcasecmp(p, id) == 0;
	}
	fclose(f);
	return found;
}

/*  Loads the image, reads its version from its own app description, and hashes it  */
static unsigned char *load_image(const char *dir, size_t *size, char *version, size_t version_size, unsigned char sha[32])
{
	char path[512];
	snprintf(path, sizeof(path), "%s/bird_watch.bin", dir);
	FILE *f = fopen(path, "rb");
	if (f == NULL) {
		return NULL;
	}
	unsigned char *buf = (unsigned char *) malloc(FW_MAX_IMAGE);
	size_t n = (buf != NULL) ? fread(buf, 1, FW_MAX_IMAGE, f) : 0;
	bool too_big = (buf != NULL && n == FW_MAX_IMAGE && fgetc(f) != EOF);
	fclose(f);
	if (buf == NULL || n < FW_DESC_OFFSET + 48 || too_big ||
	    get_u32(buf + FW_DESC_OFFSET) != FW_DESC_MAGIC) {
		printf("Firmware %s is missing, too big, or not an ESP32 app image\n", path);
		free(buf);
		return NULL;
	}
	copy_field(version, version_size, buf + FW_DESC_OFFSET + 16, 32);

	unsigned int sha_len = 0;
	if (EVP_Digest(buf, n, sha, &sha_len, EVP_sha256(), NULL) != 1 || sha_len != 32) {
		printf("Unable to hash %s\n", path);
		free(buf);
		return NULL;
	}
	*size = n;
	return buf;
}

/*  HELLO flags bits 8-15: why the unit's current boot started (ESP-IDF esp_reset_reason_t).
 *  Units before 1.4.5 send 0 here, which reads as "unknown".  */
static const char *reset_reason_name(unsigned reason)
{
	static const char *names[] = {
		"unknown", "power-on", "reset pin", "software restart", "crash", "interrupt watchdog",
		"task watchdog", "watchdog", "deep sleep wake", "brownout", "SDIO", "USB", "JTAG",
		"eFuse error", "power glitch", "CPU lockup"
	};
	return reason < sizeof(names) / sizeof(names[0]) ? names[reason] : "unknown";
}

/* ------------------------------------------------------------------------------
 *  Settings (FWH2 units, firmware 1.5.0 on): $BW_FIRMWARE_DIR/config.cfg, a key=value
 *  text of at most CFG_MAX_TEXT bytes, one file for every unit. A unit reports the
 *  CRC-32 of the text it applied; when that differs from this file's, the file is sent.
 * ------------------------------------------------------------------------------ */

#define CFG_MAX_TEXT 1024

static uint32_t crc32_of(const unsigned char *p, size_t n)
{
	uint32_t crc = 0xFFFFFFFFu;
	while (n--) {
		crc ^= *p++;
		for (int bit = 0; bit < 8; bit++) {
			crc = (crc >> 1) ^ (0xEDB88320u & -(crc & 1u));
		}
	}
	return ~crc;
}

/*  Reads the unit's settings: config-<id>.cfg if there is one (written by release.sh
 *  config from server/config-<id>.cfg: config.cfg with that unit's overrides), else
 *  config.cfg. Returns the length, 0 if there is neither, -1 if too long; *which
 *  names the file used.                                                              */
static long read_config(const char *dir, const char *id, unsigned char *buf, const char **which)
{
	static char unit_file[32];
	char path[512];
	snprintf(unit_file, sizeof(unit_file), "config-%s.cfg", id);
	snprintf(path, sizeof(path), "%s/%s", dir, unit_file);
	*which = unit_file;
	FILE *f = fopen(path, "rb");
	if (f == NULL) {
		*which = "config.cfg";
		snprintf(path, sizeof(path), "%s/config.cfg", dir);
		f = fopen(path, "rb");
	}
	if (f == NULL) {
		return 0;
	}
	size_t n = fread(buf, 1, CFG_MAX_TEXT, f);
	bool too_long = (n == CFG_MAX_TEXT && fgetc(f) != EOF);
	fclose(f);
	return too_long ? -1 : (long) n;
}

static void write_status(const char *dir, const char *id, const char *ip, const char *version,
                         unsigned battery_mv, unsigned flags, const char *rolled_back,
                         const char *config_line, const char *network_line)
{
	char path[512];
	snprintf(path, sizeof(path), "%s/status", dir);
	mkdir(dir, 0755);
	mkdir(path, 0755);
	snprintf(path, sizeof(path), "%s/status/%s", dir, id);

	time_t now = time(NULL);
	char when[32];
	strftime(when, sizeof(when), "%Y-%m-%d %H:%M:%S", localtime(&now));

	FILE *f = fopen(path, "w");
	if (f == NULL) {
		printf("Unable to write %s\n", path);
		return;
	}
	fprintf(f, "time=%s\nip=%s\nversion=%s\nbattery_mv=%u\non_trial=%u\nrolled_back=%s\nlast_reset=%s\n",
	        when, ip, version, battery_mv, flags & 1u, rolled_back, reset_reason_name(flags >> 8));
	fprintf(f, "%s%s", config_line, network_line);
	fclose(f);
}

static void handle_firmware(int fd, const char *ip)
{
	/*  FWH1 (64 bytes, firmware before 1.5.0), FWH2 (72: adds the settings CRC) or
	 *  FWH3 (120, from 1.5.1: adds the mobile network)  */
	unsigned char hello[FW_HELLO_LEN + 56] = {0};
	if (!recv_exact(fd, hello, FW_HELLO_LEN) ||
	    (memcmp(hello, "FWH1", 4) != 0 && memcmp(hello, "FWH2", 4) != 0 && memcmp(hello, "FWH3", 4) != 0)) {
		printf("FW %s: no valid HELLO\n", ip);
		return;
	}
	bool fwh3 = memcmp(hello, "FWH3", 4) == 0;
	bool fwh2 = fwh3 || memcmp(hello, "FWH2", 4) == 0;     /*  Has the settings fields  */
	size_t extra = fwh3 ? 56 : fwh2 ? 8 : 0;
	if (extra > 0 && !recv_exact(fd, hello + FW_HELLO_LEN, extra)) {
		printf("FW %s: incomplete HELLO\n", ip);
		return;
	}

	char id[16], version[40], rolled_back[24];
	copy_field(id, sizeof(id), hello + 4, 8);
	copy_field(version, sizeof(version), hello + 12, 32);
	unsigned battery_mv = get_u16(hello + 44);
	unsigned flags = get_u16(hello + 46);
	copy_field(rolled_back, sizeof(rolled_back), hello + 48, 16);

	if (!valid_device_id(id)) {
		printf("FW %s: rejected device id \"%s\"\n", ip, id);
		return;
	}
	printf("FW %s: unit %s running %s, battery %u mV, last reset %s%s%s%s\n", ip, id, version, battery_mv,
	       reset_reason_name(flags >> 8),
	       (flags & 1u) ? ", on trial" : "",
	       rolled_back[0] ? ", rolled back " : "", rolled_back);

	/*  Mobile network (FWH3): CSQ rssi 0-31 is -113 dBm + 2 dBm per step; 99 is unknown  */
	char network_line[200] = "";
	if (fwh3) {
		char op[24], plmn[12], radio[24], signal[32];
		copy_field(op, sizeof(op), hello + 72, 20);
		copy_field(plmn, sizeof(plmn), hello + 92, 8);
		copy_field(radio, sizeof(radio), hello + 100, 20);
		unsigned csq = hello[69];
		if (csq <= 31) {
			snprintf(signal, sizeof(signal), "%u/31 (%d dBm)", csq, -113 + 2 * (int) csq);
		} else {
			snprintf(signal, sizeof(signal), "unknown");
		}
		printf("FW %s: network %s (%s), %s, signal %s\n", id, op[0] ? op : "?", plmn[0] ? plmn : "?",
		       radio[0] ? radio : "?", signal);
		snprintf(network_line, sizeof(network_line), "network=%s\nnetwork_code=%s\nradio=%s\nsignal=%s\n",
		         op, plmn, radio, signal);
	}

	char dir[400];
	firmware_dir(dir, sizeof(dir));

	/*  Settings: compare the unit's CRC with config.cfg's  */
	unsigned char cfg[CFG_MAX_TEXT];
	const char *cfg_file = "config.cfg";
	long cfg_len = fwh2 ? read_config(dir, id, cfg, &cfg_file) : 0;
	uint32_t unit_crc = fwh2 ? get_u32(hello + 64) : 0;
	unsigned refused = fwh2 ? hello[68] : 0;
	uint32_t file_crc = cfg_len > 0 ? crc32_of(cfg, (size_t) cfg_len) : 0;
	bool send_cfg = cfg_len > 0 && unit_crc != file_crc;
	char config_line[220];
	if (!fwh2) {
		snprintf(config_line, sizeof(config_line), "config=n/a (firmware before 1.5.0)\n");
	} else {
		snprintf(config_line, sizeof(config_line), "config=%08x\nconfig_refused=%u\nconfig_current=%s\nconfig_file=%s\n",
		         unit_crc, refused,
		         cfg_len < 0 ? "no (settings file too long; not sent)" :
		         cfg_len == 0 ? "no config.cfg on the server" :
		         send_cfg ? "no (sending it now)" : "yes",
		         cfg_len == 0 ? "none" : cfg_file);
	}
	if (cfg_len < 0) {
		printf("FW %s: %s is over %d bytes; not sent\n", id, cfg_file, CFG_MAX_TEXT);
	}
	write_status(dir, id, ip, version, battery_mv, flags, rolled_back, config_line, network_line);

	if (fwh2) {
		bool sent;
		if (send_cfg) {
			unsigned char head[6] = {'C', 'F', 'G', '1', (unsigned char) (cfg_len & 0xff), (unsigned char) (cfg_len >> 8)};
			sent = send_all(fd, head, sizeof(head)) && send_all(fd, cfg, (size_t) cfg_len);
			printf("FW %s: sent settings %08x from %s (%ld bytes; unit had %08x, %u refused)\n",
			       id, file_crc, cfg_file, cfg_len, unit_crc, refused);
		} else {
			sent = send_all(fd, "CFG0", 4);
			if (refused > 0) {
				printf("FW %s: settings %08x applied, but %u value(s) were refused\n", id, unit_crc, refused);
			}
		}
		if (!sent) {
			return;
		}
	}

	unsigned char offer[FW_OFFER_LEN];
	memset(offer, 0, sizeof(offer));
	memcpy(offer, "NONE", 4);

	size_t size = 0;
	char image_version[40];
	unsigned char sha[32];
	unsigned char *image = NULL;
	if (in_rollout(dir, id)) {
		image = load_image(dir, &size, image_version, sizeof(image_version), sha);
	}
	if (image != NULL && strcmp(image_version, version) != 0) {
		memcpy(offer, "OFFR", 4);
		memcpy(offer + 4, image_version, strnlen(image_version, 31));
		put_u32(offer + 36, (uint32_t) size);
		memcpy(offer + 40, sha, 32);
	}

	bool offering = memcmp(offer, "OFFR", 4) == 0;
	if (!send_all(fd, offer, sizeof(offer)) || !offering) {
		free(image);
		return;
	}
	printf("FW %s: offered %s (%zu bytes)\n", id, image_version, size);

	/*  The unit closes here if it decides not to download (battery, blocked version)  */
	unsigned char get[FW_GET_LEN];
	if (!recv_exact(fd, get, sizeof(get)) || memcmp(get, "GET1", 4) != 0) {
		printf("FW %s: declined the offer\n", id);
		free(image);
		return;
	}
	uint32_t offset = get_u32(get + 4);
	if (offset > size) {
		printf("FW %s: invalid offset %u\n", id, offset);
		free(image);
		return;
	}

	/*  A stalled unit must not hold this process forever  */
	struct timeval send_timeout = {30, 0};
	setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &send_timeout, sizeof(send_timeout));

	/*  TEST ONLY: a byte count in test_cutoff makes the server stop there, as if the
	 *  connection had dropped, so a unit's resume can be tested. Delete the file after.  */
	size_t end = size;
	char cutoff_path[512];
	snprintf(cutoff_path, sizeof(cutoff_path), "%s/test_cutoff", dir);
	FILE *cf = fopen(cutoff_path, "r");
	if (cf != NULL) {
		unsigned long cutoff = 0;
		if (fscanf(cf, "%lu", &cutoff) == 1 && cutoff > offset && cutoff < size) {
			end = cutoff;
			printf("FW %s: TEST cutoff at %lu bytes\n", id, cutoff);
		}
		fclose(cf);
	}

	size_t pos = offset;
	while (pos < end) {
		size_t chunk = (end - pos < 4096) ? end - pos : 4096;
		if (!send_all(fd, image + pos, chunk)) {
			break;
		}
		pos += chunk;
	}
	printf("FW %s: sent %zu of %zu bytes from offset %u%s\n", id, pos - offset, size - offset, offset,
	       pos == size ? "" : " (connection lost)");
	free(image);
}


/* ------------------------------------------------------------------------------
 *  Streamed upload (firmware 1.9.0 on). The 1 KB blocks, each answered "OK###",
 *  left the link idle for a round trip per block; TCP already delivers in order
 *  and complete, so the file now goes in one stream and is checked once, at the end.
 *
 *  unit -> server   signature (8)   19 57 55 aa c0 03 f0 2f
 *  server -> unit   "READY"
 *  unit -> server   name (22, or 23 for ".flac": as the older upload), size (u32)
 *  server -> unit   "GO"  (or the connection closes: name or size refused)
 *  unit -> server   size bytes, then the CRC-32 of those bytes (u32, as zlib)
 *  server -> unit   "DONE" once the file is whole, matches its CRC and is in place;
 *                   "FAIL" if not (the unit keeps the clip and sends it again)
 *
 *  Stored as the older upload: <name>.part, renamed when whole; an upload that falls
 *  short or fails its CRC is kept as <name>.partial for inspection only.
 * ------------------------------------------------------------------------------ */

static const unsigned char stream_signature[8] = {0x19, 0x57, 0x55, 0xaa, 0xc0, 0x03, 0xf0, 0x2f};

#define STREAM_MAX_FILE (4L * 1024 * 1024)     /*  A 10 s WAV is 882,044 bytes  */

/*  CRC-32 as zlib, continued from an earlier result (start with 0)  */
static uint32_t crc32_update(uint32_t crc, const unsigned char *p, size_t n)
{
	crc = ~crc;
	while (n--) {
		crc ^= *p++;
		for (int bit = 0; bit < 8; bit++) {
			crc = (crc >> 1) ^ (0xEDB88320u & -(crc & 1u));
		}
	}
	return ~crc;
}

static double seconds_since(const struct timespec *t0)
{
	struct timespec t1;
	clock_gettime(CLOCK_MONOTONIC, &t1);
	return (double) (t1.tv_sec - t0->tv_sec) + (double) (t1.tv_nsec - t0->tv_nsec) / 1e9;
}

static void handle_stream_upload(int fd, const char *ip)
{
	if (!send_all(fd, "READY", 5)) {
		return;
	}
	char name[32] = {0};
	if (!recv_exact(fd, name, CLIP_NAME_LEN)) {
		printf("Stream %s: no file name\n", ip);
		return;
	}
	int name_len = CLIP_NAME_LEN;
	if (memcmp(name + 18, ".fla", 4) == 0) {
		if (!recv_exact(fd, name + CLIP_NAME_LEN, 1)) {
			printf("Stream %s: incomplete file name\n", ip);
			return;
		}
		name_len = FLAC_NAME_LEN;
	}
	unsigned char size_le[4];
	if (!recv_exact(fd, size_le, 4)) {
		printf("Stream %s: no size after %s\n", ip, name);
		return;
	}
	long size = (long) get_u32(size_le);
	if (!valid_clip_name(name, name_len) || (name[0] == 'D' && name[1] == '_')) {
		printf("Stream %s: rejected file name: ", ip);
		for (int i = 0; i < name_len; i++) {
			printf(isprint((unsigned char) name[i]) ? "%c" : "\\x%02x", (unsigned char) name[i]);
		}
		printf("\n");
		return;
	}
	if (size <= 0 || size > STREAM_MAX_FILE) {
		printf("Stream %s: refused %s of %ld bytes\n", ip, name, size);
		return;
	}
	char filename[512];
	if (!upload_path(name, filename, sizeof(filename))) {
		printf("No storage path for %s\n", name);
		return;
	}
	char partname[540];
	snprintf(partname, sizeof(partname), "%s.part", filename);
	FILE *part = fopen(partname, "wb");
	if (part == NULL) {
		printf("Unable to create %s\n", partname);
		return;
	}
	printf("Filename is %s (%ld bytes, streamed)\n", filename, size);
	if (!send_all(fd, "GO", 2)) {
		fclose(part);
		unlink(partname);
		return;
	}

	struct timespec t0;
	clock_gettime(CLOCK_MONOTONIC, &t0);
	static unsigned char buf[65536];
	long received = 0;
	uint32_t crc = 0;
	bool ok = true;
	while (received < size) {
		size_t want = (size_t) (size - received) < sizeof(buf) ? (size_t) (size - received) : sizeof(buf);
		ssize_t n = recv(fd, buf, want, 0);
		if (n <= 0) {
			printf("%s: %s after %ld of %ld bytes\n", name,
			       n == 0 ? "connection closed" : (errno == EAGAIN || errno == EWOULDBLOCK) ? "timed out" : strerror(errno),
			       received, size);
			ok = false;
			break;
		}
		if (fwrite(buf, 1, (size_t) n, part) != (size_t) n) {
			printf("Write to %s failed\n", partname);
			ok = false;
			break;
		}
		crc = crc32_update(crc, buf, (size_t) n);
		received += n;
	}
	double secs = seconds_since(&t0);

	unsigned char crc_le[4];
	uint32_t unit_crc = 0;
	if (ok && recv_exact(fd, crc_le, 4)) {
		unit_crc = get_u32(crc_le);
		if (unit_crc != crc) {
			printf("%s: CRC %08x does not match the unit's %08x\n", name, crc, unit_crc);
			ok = false;
		}
	} else if (ok) {
		printf("%s: no CRC after the data\n", name);
		ok = false;
	}
	if (fflush(part) != 0 || fsync(fileno(part)) != 0) {
		ok = false;
	}
	if (fclose(part) != 0) {
		printf("Closing %s failed\n", partname);
		ok = false;
	}
	if (ok && rename(partname, filename) != 0) {
		perror("rename upload");
		ok = false;
	}
	if (ok) {
		char stale[560];                /*  From an earlier attempt; the clip is whole now  */
		snprintf(stale, sizeof(stale), "%s.partial", filename);
		unlink(stale);
		send_all(fd, "DONE", 4);
		printf("Received %s: %ld bytes in %.1f s (%.1f KB/s), CRC %08x\n", name, received, secs,
		       secs > 0 ? received / 1024.0 / secs : 0.0, crc);
	} else {
		send_all(fd, "FAIL", 4);
		char partial[560];
		snprintf(partial, sizeof(partial), "%s.partial", filename);
		if (rename(partname, partial) == 0) {
			printf("Incomplete upload of %s: %ld of %ld bytes; kept as %s\n", name, received, size, partial);
		}
	}
}


void sigchld_handler(int s)
{
	(void)s; // quiet unused variable warning

	// waitpid() might overwrite errno, so we save and restore it:
	int saved_errno = errno;

	while(waitpid(-1, NULL, WNOHANG) > 0);

	errno = saved_errno;
}


// get sockaddr, IPv4 or IPv6:
void *get_in_addr(struct sockaddr *sa)
{
	if (sa->sa_family == AF_INET) {
		return &(((struct sockaddr_in*)sa)->sin_addr);
	}

	return &(((struct sockaddr_in6*)sa)->sin6_addr);
}

int main(void)
{
	// listen on sock_fd, new connection on new_fd
	int sockfd, new_fd;
	struct addrinfo hints, *servinfo, *p;
	struct sockaddr_storage their_addr; // connector's address info
	socklen_t sin_size;
	struct sigaction sa;
	int yes=1;
	char s[INET6_ADDRSTRLEN];
	int rv;

	// These can remain here as they are duplicated upon fork()
	char inbuf[BLOCKLEN];
	char nambuf[32];
	char sigbuf[16];
	char sigbytes[8] = {0x19,0x57,0x55, 0xaa, 0xc0, 0x03,0xF0, 0x0f};
	char outbuf[32];
	int i, val;
	char filename[512];
	bool connection_ok;

	time_t rawtime;
	struct tm *loctim;
	char sztime[64];

	struct timeval timeout;
	timeout.tv_sec = 15;  // 10 seconds timeout
	timeout.tv_usec = 0;  // 0 microseconds

	memset(&hints, 0, sizeof hints);
	hints.ai_family = AF_INET;
	hints.ai_socktype = SOCK_STREAM;
	hints.ai_flags = AI_PASSIVE; // use my IP

	if ((rv = getaddrinfo(NULL, SOCK_PORT, &hints, &servinfo)) != 0) {
			fprintf(stderr, "getaddrinfo: %s\n", gai_strerror(rv));
			return 1;
	}

	// loop through all the results and bind to the first we can
	for(p = servinfo; p != NULL; p = p->ai_next) {
		if ((sockfd = socket(p->ai_family, p->ai_socktype,
						p->ai_protocol)) == -1) {
				perror("server: socket");
				continue;
		}

		if (setsockopt(sockfd, SOL_SOCKET, SO_REUSEADDR, &yes,
						sizeof(int)) == -1) {
				perror("setsockopt");
				exit(1);
		}

		if (bind(sockfd, p->ai_addr, p->ai_addrlen) == -1) {
				close(sockfd);
				perror("server: bind");
				continue;
		}

		break;
	}

	freeaddrinfo(servinfo); // all done with this structure

	if (p == NULL)  {
		fprintf(stderr, "server: failed to bind\n");
		exit(1);
	}

	if (listen(sockfd, BACKLOG) == -1) {
		perror("listen");
		exit(1);
	}

	sa.sa_handler = sigchld_handler; // reap all dead processes
	sigemptyset(&sa.sa_mask);
	sa.sa_flags = SA_RESTART;
	if (sigaction(SIGCHLD, &sa, NULL) == -1) {
		perror("sigaction");
		exit(1);
	}

	printf("server: waiting for connections on port: %s...\n", SOCK_PORT);

	while(1) {  // main accept() loop
		sin_size = sizeof their_addr;
		new_fd = accept(sockfd, (struct sockaddr *)&their_addr, &sin_size);

		if (new_fd == -1) {
			perror("accept");
			continue;
		}

		/*  Make a note of the time of this connection  */
		time(&rawtime);
		loctim = localtime(&rawtime);
		sprintf(sztime, "%04d:%02d:%02d %02d:%02d", loctim->tm_year+1900, loctim->tm_mon+1, loctim->tm_mday, loctim->tm_hour, loctim->tm_min);

		sockaddr_in * p_addr = (sockaddr_in *) get_in_addr((struct sockaddr *)&their_addr);
		inet_ntop(their_addr.ss_family, p_addr, s, sizeof s);
		printf("%s: Incoming connection from %s\n", sztime, s);

		if (!fork()) { // CHILD PROCESS WORKER
			close(sockfd); // Child doesn't need the listener

			// Prevent crash if writing to a suddenly disconnected socket
			signal(SIGPIPE, SIG_IGN);

			// Attach the 10-second timeout
			if (setsockopt(new_fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) < 0) {
				perror("setsockopt SO_RCVTIMEO failed");
			}

			memset(sigbuf, 0, 16);
			val = recv(new_fd, sigbuf, 8, 0);

			if (val <= 0) {
				if (val < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
						printf("Timeout waiting for filename\n");
				} else {
						perror("recv filename error or disconnect");
				}
				close(new_fd);
				exit(1);
			}

			/*  The signature selects the conversation: clip upload, or firmware check  */
			if (val == 8 && memcmp(sigbuf, fw_signature, 8) == 0) {
				handle_firmware(new_fd, s);
				close(new_fd);
				exit(0);
			}
			if (val == 8 && memcmp(sigbuf, stream_signature, 8) == 0) {
				handle_stream_upload(new_fd, s);
				close(new_fd);
				exit(0);
			}

			bool miss = false;
			for (i = 0; i < 8; i++){
				miss = sigbytes[i] != sigbuf[i];
				if (miss) {
					printf("Signature mis-match\n");
					close(new_fd);
					exit(1);
				}
			}





				//			if (!fork()) { // this is the (new) child process
				//				close(sockfd); // child (original process) doesn't need the listener
				//				/*  Indicate server is ready to receive the file  */
				//				if (send(new_fd, "READY", 5, 0) == -1) {
				//					perror("send");
				//				}
				//				else {
				//					/*  Expect filename "D_xxxx_dddhhmmss.wav"  */
				//					memset(nambuf, 0, 32);
				//					val = recv(new_fd, nambuf, 20, 0);
				//					sprintf(filename, "%s", nambuf);
				//					printf("Filename is %s\r\n", filename);
				//					send(new_fd, "GO", 2, 0);
				//					printf("Waiting for %s body\r\n", filename);
				//					val = BLOCKLEN;
				//					i = 0;
				//					while (val > 0) {
				//						memset(inbuf, 0, BLOCKLEN);
				//						val = recv(new_fd, inbuf, BLOCKLEN, 0);
				//						if (val > 0) {
				//							storeblock(filename, inbuf, val);
				//							i++;
				//		//					sleep(1);
				//							//sprintf(outbuf, "OK%03d", i);
				//							//send(new_fd, outbuf, 5, 0);
				//							printf("Received block %03d, %04d bytes\r\n", i, val);
				//						}
				//						else {
				//							printf("Receive reports : %d\r\n", val);
				//						}
				//					}
				//					//printf ("Sending DONE\r\n", i);
				//					send(new_fd, "DONE", 4, 0);
				//					time(&rawtime);
				//					loctim = localtime(&rawtime);
				//					sprintf(sztime, "%04d/%02d/%02d %02d:%02d", loctim->tm_year+1900, loctim->tm_mon, loctim->tm_mday, loctim->tm_hour, loctim->tm_min);
				//					printf ("%s  Received %d packets total for file %s\n\n", sztime, i, filename);
				//				}
				//






















			/*  Indicate server is ready to receive the file  */
			if (send(new_fd, "READY", 5, 0) == -1) {
				perror("send");
			}
			else {

				/*  Expect filename "Dxxxxxxyydddhhmmss.wav" or, from 1.7.0, ".flac" (older units: "D_xxxx_yydddhhmmss.wav")  */
				/*  A name can arrive split across packets, so collect all 22 bytes;
				 *  a shorter one ends with the 15 s timeout and is refused below  */
				memset(nambuf, 0, 32);
				val = 0;
				while (val < CLIP_NAME_LEN) {
					int got = recv(new_fd, nambuf + val, CLIP_NAME_LEN - val, 0);
					if (got <= 0) {
						break;
					}
					val += got;
				}
				if (val <= 0) {
					printf("No filename received\n");
					close(new_fd);
					exit(1);
				}
				/*  A FLAC clip (1.7.0 on): one more name byte, then its size, 4 bytes little endian  */
				long expected_size = -1;
				if (val == CLIP_NAME_LEN && memcmp(nambuf + 18, ".fla", 4) == 0) {
					unsigned char size_le[4];
					int got = 0;
					while (val < FLAC_NAME_LEN) {
						int r = recv(new_fd, nambuf + val, FLAC_NAME_LEN - val, 0);
						if (r <= 0) {
							break;
						}
						val += r;
					}
					while (val == FLAC_NAME_LEN && got < 4) {
						int r = recv(new_fd, size_le + got, 4 - got, 0);
						if (r <= 0) {
							break;
						}
						got += r;
					}
					if (got == 4) {
						expected_size = (long) size_le[0] | ((long) size_le[1] << 8) |
						                ((long) size_le[2] << 16) | ((long) size_le[3] << 24);
					}
					if (expected_size <= 0 || expected_size > 999L * BLOCKLEN) {
						printf("No valid size after FLAC name from %s\n", s);
						close(new_fd);
						exit(1);
					}
				}
				if (!valid_clip_name(nambuf, val)) {
					printf("Rejected filename from %s: ", s);
					for (i = 0; i < val; i++) {
						printf(isprint((unsigned char) nambuf[i]) ? "%c" : "\\x%02x", (unsigned char) nambuf[i]);
					}
					printf("\n");
					close(new_fd);
					exit(1);
				}
				memset(filename, 0, sizeof(filename));
				if (!upload_path(nambuf, filename, sizeof(filename))) {
					printf("No storage path for %s\n", nambuf);
					close(new_fd);
					exit(1);
				}
				/*  Received into <name>.part, and renamed only once the upload is known to be
				 *  whole, so a file never holds a partial upload with a resend after it
				 *  (before 1.7.0 each block was appended to the clip itself)             */
				char partname[540];
				snprintf(partname, sizeof(partname), "%s.part", filename);
				FILE *part = fopen(partname, "wb");
				if (part == NULL) {
					printf("Unable to create %s\n", partname);
					close(new_fd);
					exit(1);
				}
				long received = 0;
				printf("Filename is %s\r\n", filename);

				if (send(new_fd, "GO", 2, 0) == -1) {
						perror("send GO failed");
						fclose(part);
						unlink(partname);
						close(new_fd);
						exit(1);
				}

				printf("Waiting for %s body\r\n", nambuf);
				i = 0;
				connection_ok = true;

				// Corrected & safe data stream loop
				while (connection_ok) {
					memset(inbuf, 0, BLOCKLEN);
					val = recv(new_fd, inbuf, BLOCKLEN, 0);

					if (val < 0) {
						if (errno == EAGAIN || errno == EWOULDBLOCK) {
								printf("Timeout reached reading file %s body.\n", nambuf);
						} else {
								perror("recv body error");
						}
						connection_ok = false;
						break;
					}
					if (val == 0) {
						printf("Client closed connection gracefully.\n");
						break;
					}

					// Process valid data inside the loop
					if (fwrite(inbuf, 1, val, part) != (size_t) val) {
						printf("Write to %s failed\n", partname);
						connection_ok = false;
						break;
					}
					received += val;
					i++;

					sprintf(outbuf, "OK%03d", i);
					if (send(new_fd, outbuf, 5, 0) == -1) {
						perror("send OK ack failed");
						connection_ok = false;
						break;
					}
					if ((i % 55) == 0) {
						printf("%s:%03d\r\n", nambuf, i);
					}
				}

				// Only send DONE if the connection didn't experience an error/timeout
				if (connection_ok) {
					send(new_fd, "DONE", 4, 0);
					time(&rawtime);
					loctim = localtime(&rawtime);
					sprintf(sztime, "%04d/%02d/%02d %02d:%02d", loctim->tm_year+1900, loctim->tm_mon+1, loctim->tm_mday, loctim->tm_hour, loctim->tm_min);
					printf("%s Received %d packets total for file %s\n\n", sztime, i, nambuf);
				}

				/*  Whole: replaces any earlier copy.  Not whole: kept as <name>.partial, for
				 *  inspection only; the unit sends the clip again unless it saw every block
				 *  acknowledged, and a .wav that closed normally is kept as received          */
				bool closed_normally = connection_ok;
				if (fclose(part) != 0) {
					printf("Closing %s failed\n", partname);
					closed_normally = false;
				}
				bool whole = upload_complete(nambuf, partname, received, expected_size, closed_normally);
				if (whole || (closed_normally && !is_flac_name(nambuf))) {
					if (!whole) {
						printf("Warning: %s size does not match its header (%ld bytes); kept as received\n",
						       nambuf, received);
					}
					if (rename(partname, filename) != 0) {
						perror("rename upload");
					} else {
						char stale[560];        /*  From an earlier attempt; the clip is whole now  */
						snprintf(stale, sizeof(stale), "%s.partial", filename);
						unlink(stale);
					}
				} else {
					char partial[560];
					snprintf(partial, sizeof(partial), "%s.partial", filename);
					rename(partname, partial);
					printf("Incomplete upload of %s: %ld bytes%s; kept as %s\n", nambuf, received,
					       expected_size > 0 ? " of the size the unit sent" : "", partial);
				}

				// Guaranteed child cleanup
				close(new_fd);
				exit(0);
			}	// <--- CHILD PROCESS ENDS HERE
		}
		// PARENT PROCESS CONTINUES HERE
		close(new_fd); // Parent closes its reference to hand it completely to the child
	} // <--- MAIN ACCEPT LOOP ENDS HERE

	return 0;
}

int storeblock(char * filename, char * block, int blocksize) {

	int ret = -1;
	FILE * f_out = NULL;

	f_out = fopen(filename, "a" );
	if (f_out != NULL) {
		ret = fwrite(block, 1, blocksize, f_out);
		fclose(f_out);
	}
	else {
		printf("Unable to open file %s\r\n", filename);
	}
	return(ret);
}

