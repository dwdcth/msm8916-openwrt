/*
 * imsdcm - Lightweight C AP-side IMS data connection service (QMI 770 over QRTR).
 *
 * Implements the postmarketOS 81voltd / ufi-voice imsdcm wire protocol without
 * requiring Python or audio packages. Manages IMS PDN bearers via ModemManager
 * (mmcli) and monitors bearer/modem health so SMS-over-IMS and VoLTE recover
 * cleanly across reboots and modem SSRs.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <linux/qrtr.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define SERVICE 770
#define VERSION 1
#define INSTANCE 0
#define STATE_FILE "/tmp/imsdcm.state"
#define KICK_FILE  "/tmp/imsdcm.kick"
#define KICK_BASE  180
#define KICK_MAX   3600
#define MAX_CONNS  8
#define MAX_CLIENTS 8

#define QRTR_PORT_CTRL_VAL       0xfffffffeU
#define QRTR_TYPE_NEW_SERVER_VAL 4U
#define QRTR_TYPE_DEL_CLIENT_VAL 6U

struct conn_entry {
	int active;
	char apn[64];
	char bearer[128];
	uint32_t fam;
	uint32_t conn;
	uint32_t sub;
};

struct client_entry {
	int used;
	struct sockaddr_qrtr addr;
};

static struct conn_entry g_conns[MAX_CONNS];
static struct client_entry g_clients[MAX_CLIENTS];
static char g_modem_path[128];
static uint16_t g_ind_txn = 1;
static time_t g_idle_since;
static volatile sig_atomic_t g_stop = 0;

static void on_sig(int sig) {
	(void)sig;
	g_stop = 1;
}

static time_t mono_sec(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec;
}

static void logts(const char *fmt, ...) {
	time_t now = time(NULL);
	struct tm tm;
	localtime_r(&now, &tm);
	fprintf(stderr, "%02d:%02d:%02d imsdcm: ", tm.tm_hour, tm.tm_min, tm.tm_sec);
	va_list ap;
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fprintf(stderr, "\n");
	fflush(stderr);
}

static size_t put_tlv(uint8_t *p, uint8_t t, const void *v, uint16_t l) {
	p[0] = t;
	p[1] = l & 0xff;
	p[2] = (l >> 8) & 0xff;
	if (l) memcpy(p + 3, v, l);
	return 3 + l;
}

static size_t build_qmi(uint8_t *out, uint8_t ctl, uint16_t txn, uint16_t msg,
			const uint8_t *body, uint16_t blen) {
	out[0] = ctl;
	out[1] = txn & 0xff;
	out[2] = txn >> 8;
	out[3] = msg & 0xff;
	out[4] = msg >> 8;
	out[5] = blen & 0xff;
	out[6] = blen >> 8;
	if (blen) memcpy(out + 7, body, blen);
	return 7 + blen;
}

static void send_pkt(int fd, const struct sockaddr_qrtr *dst, const uint8_t *buf, size_t len) {
	if (sendto(fd, buf, len, 0, (const struct sockaddr *)dst, sizeof(*dst)) < 0) {
		logts("TX (%u:%u) failed: %s", dst->sq_node, dst->sq_port, strerror(errno));
		return;
	}
	char hex[256];
	size_t n = len < 120 ? len : 120;
	for (size_t i = 0; i < n; i++) sprintf(hex + i * 2, "%02x", buf[i]);
	hex[n * 2] = 0;
	logts("TX (%u:%u) %s%s", dst->sq_node, dst->sq_port, hex, len > n ? "..." : "");
}

static int run_cmd(const char *cmd, char *out, size_t cap) {
	FILE *fp = popen(cmd, "r");
	if (!fp) {
		if (cap) out[0] = 0;
		return -1;
	}
	size_t pos = 0;
	while (pos + 1 < cap) {
		size_t r = fread(out + pos, 1, cap - 1 - pos, fp);
		if (!r) break;
		pos += r;
	}
	if (cap) out[pos] = 0;
	return pclose(fp);
}

static int any_active_conn(void) {
	for (int i = 0; i < MAX_CONNS; i++)
		if (g_conns[i].active) return 1;
	return 0;
}

static void save_state(void) {
	FILE *f = fopen(STATE_FILE, "w");
	if (!f) return;
	for (int i = 0; i < MAX_CONNS; i++) {
		if (g_conns[i].active) {
			fprintf(f, "%d,%u,%u,%u\n", i, g_conns[i].fam,
				g_conns[i].conn, g_conns[i].sub);
		}
	}
	fclose(f);
}

static int client_known(const struct sockaddr_qrtr *addr) {
	for (int i = 0; i < MAX_CLIENTS; i++) {
		if (g_clients[i].used &&
		    g_clients[i].addr.sq_node == addr->sq_node &&
		    g_clients[i].addr.sq_port == addr->sq_port)
			return 1;
	}
	return 0;
}

static void client_add(const struct sockaddr_qrtr *addr) {
	if (client_known(addr)) return;
	for (int i = 0; i < MAX_CLIENTS; i++) {
		if (!g_clients[i].used) {
			g_clients[i].used = 1;
			g_clients[i].addr = *addr;
			return;
		}
	}
}

static void client_del(uint32_t node, uint32_t port) {
	for (int i = 0; i < MAX_CLIENTS; i++) {
		if (g_clients[i].used &&
		    g_clients[i].addr.sq_node == node &&
		    g_clients[i].addr.sq_port == port) {
			g_clients[i].used = 0;
		}
	}
}

static void report_stale(int fd, const struct sockaddr_qrtr *addr) {
	FILE *f = fopen(STATE_FILE, "r");
	if (!f) return;
	int local;
	unsigned fam, conn, sub;
	while (fscanf(f, "%d,%u,%u,%u", &local, &fam, &conn, &sub) == 4) {
		logts("stale connection local=%d conn=%u: reporting down", local, conn);
		uint8_t body[64], pkt[72];
		uint16_t dn[2] = {0, 13};
		uint8_t lid = (uint8_t)local;
		uint32_t c32 = conn, s32 = sub;
		size_t bl = 0;
		bl += put_tlv(body + bl, 0x02, dn, 4);
		bl += put_tlv(body + bl, 0x01, &lid, 1);
		bl += put_tlv(body + bl, 0x10, &c32, 4);
		bl += put_tlv(body + bl, 0x12, &s32, 4);
		send_pkt(fd, addr, pkt, build_qmi(pkt, 4, g_ind_txn++, 0x20, body, bl));
	}
	fclose(f);
	f = fopen(STATE_FILE, "w");
	if (f) fclose(f);
}

static int get_modem_path(char *buf, size_t cap) {
	char out[1024];
	run_cmd("timeout 10 mmcli -L 2>/dev/null", out, sizeof(out));
	char *p = strstr(out, "/org/freedesktop/ModemManager1/Modem/");
	if (!p || cap == 0) {
		if (cap) buf[0] = 0;
		return -1;
	}
	size_t i = 0;
	while (p[i] && p[i] != ' ' && p[i] != '\t' && p[i] != '\r' && p[i] != '\n' && i + 1 < cap) {
		buf[i] = p[i];
		i++;
	}
	buf[i] = 0;
	return 0;
}

static int get_kv_field(const char *kv, const char *key, char *val, size_t vcap) {
	size_t klen = strlen(key);
	const char *p = kv;
	while (p && *p) {
		const char *nl = strchr(p, '\n');
		if (strncmp(p, key, klen) == 0 && (p[klen] == ' ' || p[klen] == ':')) {
			const char *c = strchr(p, ':');
			if (c && (!nl || c < nl)) {
				c++;
				while (*c == ' ' || *c == '\t') c++;
				size_t len = nl ? (size_t)(nl - c) : strlen(c);
				while (len > 0 && (c[len - 1] == '\r' || c[len - 1] == ' ')) len--;
				if (len >= vcap) len = vcap - 1;
				memcpy(val, c, len);
				val[len] = 0;
				return 0;
			}
		}
		p = nl ? nl + 1 : NULL;
	}
	val[0] = 0;
	return -1;
}

static int wait_attached(char *mpath, size_t cap) {
	time_t deadline = mono_sec() + 30;
	char out[8192], val[64];
	while (mono_sec() < deadline && !g_stop) {
		if (get_modem_path(mpath, cap) == 0) {
			char cmd[256];
			snprintf(cmd, sizeof(cmd), "timeout 10 mmcli -m %s -K 2>/dev/null", mpath);
			run_cmd(cmd, out, sizeof(out));
			if (get_kv_field(out, "modem.3gpp.packet-service-state", val, sizeof(val)) == 0 &&
			    strcmp(val, "attached") == 0) {
				/* Give netifd up to 25s to claim wwan0 for default data first. */
				time_t w = mono_sec() + 25;
				while (mono_sec() < w && !g_stop) {
					char uout[512];
					run_cmd("ifstatus modem 2>/dev/null | grep -q '\"up\": true' && echo UP", uout, sizeof(uout));
					if (strstr(uout, "UP")) break;
					usleep(500000);
				}
				/* Ensure ims-profile-setup has flagged profile IMCN=1 / PCSCF-via-PCO=1. */
				time_t pw = mono_sec() + 5;
				while (mono_sec() < pw && !g_stop && access("/var/run/ims-profile-ready", F_OK) != 0)
					usleep(200000);
				return 0;
			}
		}
		usleep(500000);
	}
	return -1;
}

static void drop_old_ims_bearers(void) {
	char out[8192], cmd[256], bout[4096], apn[64];
	run_cmd("timeout 10 mmcli -m any -K 2>/dev/null", out, sizeof(out));
	char *line = out;
	while (line && *line) {
		char *nl = strchr(line, '\n');
		if (nl) *nl = 0;
		if (strncmp(line, "modem.generic.bearers.value", 27) == 0) {
			char *c = strchr(line, ':');
			if (c) {
				c++;
				while (*c == ' ') c++;
				snprintf(cmd, sizeof(cmd), "timeout 10 mmcli -b %s -K 2>/dev/null", c);
				run_cmd(cmd, bout, sizeof(bout));
				if (get_kv_field(bout, "bearer.properties.apn", apn, sizeof(apn)) == 0 &&
				    strcmp(apn, "ims") == 0) {
					logts("dropping old ims bearer %s", c);
					snprintf(cmd, sizeof(cmd),
						 "timeout 15 mmcli -b %s --disconnect >/dev/null 2>&1; "
						 "timeout 15 mmcli -m any --delete-bearer=%s >/dev/null 2>&1", c, c);
					system(cmd);
				}
			}
		}
		line = nl ? nl + 1 : NULL;
	}
}

static void indicate_conn(int fd, int local, const char *ip) {
	struct conn_entry *c = &g_conns[local];
	uint8_t body[256], pkt[264];
	uint8_t lid = (uint8_t)local;
	size_t bl = 0;
	if (ip && ip[0]) {
		uint16_t ok[2] = {0, 0};
		bl += put_tlv(body + bl, 0x02, ok, 4);
		bl += put_tlv(body + bl, 0x01, &lid, 1);
		bl += put_tlv(body + bl, 0x10, &c->conn, 4);
		uint8_t a[140];
		uint8_t slen = (uint8_t)strlen(ip);
		memcpy(a, &c->fam, 4);
		a[4] = slen;
		memcpy(a + 5, ip, slen);
		bl += put_tlv(body + bl, 0x11, a, 5 + slen);
		bl += put_tlv(body + bl, 0x12, &c->sub, 4);
	} else {
		uint16_t dn[2] = {0, 13};
		bl += put_tlv(body + bl, 0x02, dn, 4);
		bl += put_tlv(body + bl, 0x01, &lid, 1);
		bl += put_tlv(body + bl, 0x10, &c->conn, 4);
		bl += put_tlv(body + bl, 0x12, &c->sub, 4);
	}
	size_t plen = build_qmi(pkt, 4, g_ind_txn++, 0x20, body, bl);
	for (int i = 0; i < MAX_CLIENTS; i++) {
		if (g_clients[i].used)
			send_pkt(fd, &g_clients[i].addr, pkt, plen);
	}
}

static void drop_conn(int fd, int local) {
	indicate_conn(fd, local, NULL);
	g_conns[local].active = 0;
	g_conns[local].bearer[0] = 0;
	save_state();
}

static int ims_registered(void) {
	char out[2048];
	run_cmd("timeout 10 qmicli -d qrtr://0 --imsa-get-ims-registration-status 2>/dev/null", out, sizeof(out));
	if (strstr(out, "Status: 'registered'")) return 1;
	/* MPSS.DPM.1.0 returns 4-byte reg status that libqmi omits, so check services-status too. */
	run_cmd("timeout 10 qmicli -d qrtr://0 --imsa-get-ims-services-status 2>/dev/null", out, sizeof(out));
	if (strstr(out, "Status: 'available'")) return 1;
	return 0;
}

static void watchdog(int fd) {
	char cmd[256], out[4096], val[64];
	for (int i = 0; i < MAX_CONNS; i++) {
		if (!g_conns[i].active) continue;
		snprintf(cmd, sizeof(cmd), "timeout 10 mmcli -b %s -K 2>/dev/null", g_conns[i].bearer);
		run_cmd(cmd, out, sizeof(out));
		if (get_kv_field(out, "bearer.status.connected", val, sizeof(val)) != 0 ||
		    strcmp(val, "yes") != 0) {
			logts("bearer %s is gone, reporting connection %d down", g_conns[i].bearer, i);
			if (g_conns[i].bearer[0]) {
				snprintf(cmd, sizeof(cmd),
					 "timeout 15 mmcli -m any --delete-bearer=%s >/dev/null 2>&1",
					 g_conns[i].bearer);
				system(cmd);
			}
			drop_conn(fd, i);
		}
	}

	if (g_modem_path[0]) {
		char cur[128];
		if (get_modem_path(cur, sizeof(cur)) == 0 && strcmp(cur, g_modem_path) != 0) {
			logts("modem %s is now %s: restarting", g_modem_path, cur);
			exit(1);
		}
	}

	time_t now = mono_sec();
	if (any_active_conn() || ims_registered()) {
		g_idle_since = now;
		unlink(KICK_FILE);
		return;
	}

	int limit = KICK_BASE;
	FILE *f = fopen(KICK_FILE, "r");
	if (f) {
		int saved = 0;
		if (fscanf(f, "%d", &saved) == 1 && saved > limit) limit = saved;
		fclose(f);
	}
	if (now - g_idle_since > limit) {
		logts("no IMS connection for %lds: restarting", (long)(now - g_idle_since));
		int next = limit * 2;
		if (next > KICK_MAX) next = KICK_MAX;
		f = fopen(KICK_FILE, "w");
		if (f) { fprintf(f, "%d\n", next); fclose(f); }
		exit(1);
	}
}

int main(void) {
	signal(SIGPIPE, SIG_IGN);
	signal(SIGTERM, on_sig);
	signal(SIGINT, on_sig);

	int fd = socket(AF_QIPCRTR, SOCK_DGRAM, 0);
	if (fd < 0) { perror("socket AF_QIPCRTR"); return 1; }
	struct sockaddr_qrtr me = {0};
	socklen_t sl = sizeof(me);
	if (getsockname(fd, (struct sockaddr *)&me, &sl) < 0) { perror("getsockname"); return 1; }
	me.sq_port = 0;
	if (bind(fd, (struct sockaddr *)&me, sizeof(me)) < 0) { perror("bind"); return 1; }
	sl = sizeof(me);
	getsockname(fd, (struct sockaddr *)&me, &sl);

	uint32_t pub[5] = {
		QRTR_TYPE_NEW_SERVER_VAL, SERVICE,
		(INSTANCE << 8) | VERSION, me.sq_node, me.sq_port
	};
	struct sockaddr_qrtr ctrl = {
		.sq_family = AF_QIPCRTR,
		.sq_node = me.sq_node,
		.sq_port = QRTR_PORT_CTRL_VAL
	};
	if (sendto(fd, pub, sizeof(pub), 0, (struct sockaddr *)&ctrl, sizeof(ctrl)) < 0) {
		perror("publish");
		return 1;
	}
	logts("published service %d v%d i%d at %u:%u", SERVICE, VERSION, INSTANCE, me.sq_node, me.sq_port);

	g_idle_since = mono_sec();
	time_t next_check = g_idle_since + 30;
	uint8_t buf[4096];

	while (!g_stop) {
		time_t now = mono_sec();
		if (now >= next_check) {
			watchdog(fd);
			next_check = mono_sec() + 15;
		}

		fd_set rfds;
		FD_ZERO(&rfds);
		FD_SET(fd, &rfds);
		struct timeval tv = { .tv_sec = 1, .tv_usec = 0 };
		int r = select(fd + 1, &rfds, NULL, NULL, &tv);
		if (r <= 0) continue;

		struct sockaddr_qrtr src = {0};
		socklen_t srclen = sizeof(src);
		ssize_t n = recvfrom(fd, buf, sizeof(buf), 0, (struct sockaddr *)&src, &srclen);
		if (n <= 0) continue;
		if (src.sq_port == QRTR_PORT_CTRL_VAL) {
			if (n >= 12) {
				uint32_t cmd, node, port;
				memcpy(&cmd, buf, 4);
				memcpy(&node, buf + 4, 4);
				memcpy(&port, buf + 8, 4);
				if (cmd == QRTR_TYPE_DEL_CLIENT_VAL) {
					client_del(node, port);
					logts("client gone (%u:%u)", node, port);
				}
			}
			continue;
		}

		char hex[256];
		size_t hn = (size_t)n < 120 ? (size_t)n : 120;
		for (size_t i = 0; i < hn; i++) sprintf(hex + i * 2, "%02x", buf[i]);
		hex[hn * 2] = 0;
		logts("RX (%u:%u) len=%zd %s%s", src.sq_node, src.sq_port, n, hex, (size_t)n > hn ? "..." : "");
		if (n < 7) continue;

		if (!client_known(&src) && !any_active_conn())
			report_stale(fd, &src);
		client_add(&src);

		uint16_t txn = buf[1] | (buf[2] << 8);
		uint16_t msg = buf[3] | (buf[4] << 8);
		uint16_t ln  = buf[5] | (buf[6] << 8);

		const uint8_t *t01 = NULL, *t10 = NULL, *t13 = NULL;
		uint16_t l01 = 0, l10 = 0, l13 = 0;
		size_t p = 7, end = 7 + ln;
		if (end > (size_t)n) end = (size_t)n;
		while (p + 3 <= end) {
			uint8_t t = buf[p];
			uint16_t l = buf[p + 1] | (buf[p + 2] << 8);
			if (p + 3 + l > end) break;
			if (t == 0x01) { t01 = buf + p + 3; l01 = l; }
			else if (t == 0x10) { t10 = buf + p + 3; l10 = l; }
			else if (t == 0x13) { t13 = buf + p + 3; l13 = l; }
			p += 3 + l;
		}

		uint8_t body[512], pkt[520];
		uint16_t okres[2] = {0, 0};
		uint16_t err1[2] = {1, 1};

		if (msg == 0x20) {
			char apn[64] = "ims";
			uint32_t unk = 0, sel = 0, fam = 1;
			uint16_t p3gpp = 0, p3gpp2 = 0;
			if (t01 && l01 >= 1) {
				uint8_t an = t01[0];
				if (an < sizeof(apn) && 1 + an <= l01) {
					memcpy(apn, t01 + 1, an);
					apn[an] = 0;
				}
				if (1 + an + 16 <= l01) {
					memcpy(&unk, t01 + 1 + an, 4);
					memcpy(&sel, t01 + 5 + an, 4);
					memcpy(&fam, t01 + 9 + an, 4);
					memcpy(&p3gpp, t01 + 13 + an, 2);
					memcpy(&p3gpp2, t01 + 15 + an, 2);
				}
			}
			uint32_t conn = 0, sub = 0;
			if (t10 && l10 >= 4) memcpy(&conn, t10, 4);
			if (t13 && l13 >= 4) memcpy(&sub, t13, 4);
			logts("start_connection apn='%s' fam=%u p3gpp=%u conn=%u sub=%u",
			      apn, fam, p3gpp, conn, sub);

			if (!g_modem_path[0]) {
				if (wait_attached(g_modem_path, sizeof(g_modem_path)) != 0) {
					logts("modem did not attach in time");
					size_t bl = put_tlv(body, 0x02, err1, 4);
					send_pkt(fd, &src, pkt, build_qmi(pkt, 2, txn, 0x20, body, bl));
					continue;
				}
				drop_old_ims_bearers();
			}

			int slot = -1;
			for (int i = 0; i < MAX_CONNS; i++) {
				if (!g_conns[i].active) { slot = i; break; }
			}
			if (slot < 0) slot = 0;

			char cmd[256], out[4096], bpath[128] = {0};
			const char *iptype = (fam == 1) ? "ipv6" : (fam == 0) ? "ipv4" : "ipv4v6";
			snprintf(cmd, sizeof(cmd),
				 "timeout 20 mmcli -m any --create-bearer='apn=%s,ip-type=%s' 2>&1", apn, iptype);
			run_cmd(cmd, out, sizeof(out));
			char *bp = strstr(out, "/org/freedesktop/ModemManager1/Bearer/");
			if (!bp) {
				logts("create-bearer failed: %s", out);
				size_t bl = put_tlv(body, 0x02, err1, 4);
				send_pkt(fd, &src, pkt, build_qmi(pkt, 2, txn, 0x20, body, bl));
				continue;
			}
			sscanf(bp, "%127s", bpath);
			snprintf(cmd, sizeof(cmd), "timeout 20 mmcli -b %s --connect 2>&1", bpath);
			int rc = run_cmd(cmd, out, sizeof(out));
			if (rc != 0) {
				logts("connect %s failed: %s", bpath, out);
				snprintf(cmd, sizeof(cmd),
					 "timeout 15 mmcli -m any --delete-bearer=%s >/dev/null 2>&1", bpath);
				system(cmd);
				size_t bl = put_tlv(body, 0x02, err1, 4);
				send_pkt(fd, &src, pkt, build_qmi(pkt, 2, txn, 0x20, body, bl));
				continue;
			}

			struct conn_entry *c = &g_conns[slot];
			c->active = 1;
			snprintf(c->apn, sizeof(c->apn), "%s", apn);
			snprintf(c->bearer, sizeof(c->bearer), "%s", bpath);
			c->fam = fam;
			c->conn = conn;
			c->sub = sub;
			save_state();

			uint8_t lid = (uint8_t)slot;
			size_t bl = 0;
			bl += put_tlv(body + bl, 0x02, okres, 4);
			bl += put_tlv(body + bl, 0x10, &lid, 1);
			bl += put_tlv(body + bl, 0x11, &conn, 4);
			bl += put_tlv(body + bl, 0x12, &sub, 4);
			send_pkt(fd, &src, pkt, build_qmi(pkt, 2, txn, 0x20, body, bl));

			snprintf(cmd, sizeof(cmd), "timeout 10 mmcli -b %s -K 2>/dev/null", bpath);
			run_cmd(cmd, out, sizeof(out));
			char ip[128] = {0}, iface[32] = {0};
			const char *k1 = (fam == 0) ? "bearer.ipv4-config.address" : "bearer.ipv6-config.address";
			const char *k2 = (fam == 0) ? "bearer.ipv6-config.address" : "bearer.ipv4-config.address";
			get_kv_field(out, "bearer.status.interface", iface, sizeof(iface));
			if (get_kv_field(out, k1, ip, sizeof(ip)) != 0 || strcmp(ip, "--") == 0) {
				if (get_kv_field(out, k2, ip, sizeof(ip)) == 0 && strcmp(ip, "--") != 0)
					c->fam = (fam == 0) ? 1 : 0;
				else
					ip[0] = 0;
			}
			logts("bearer %s iface=%s fam=%u ip='%s'", bpath, iface, c->fam, ip);
			indicate_conn(fd, slot, ip[0] ? ip : NULL);
		} else if (msg == 0x21) {
			uint8_t loc = (t01 && l01 >= 1) ? t01[0] : 0xff;
			uint32_t echo = 0;
			if (t10 && l10 >= 4) memcpy(&echo, t10, 4);
			logts("stop_connection local=%u echo=%u", loc, echo);
			int known = (loc < MAX_CONNS && g_conns[loc].active);
			if (known && g_conns[loc].bearer[0]) {
				char cmd[256];
				snprintf(cmd, sizeof(cmd),
					 "timeout 15 mmcli -b %s --disconnect >/dev/null 2>&1; "
					 "timeout 15 mmcli -m any --delete-bearer=%s >/dev/null 2>&1",
					 g_conns[loc].bearer, g_conns[loc].bearer);
				system(cmd);
			}
			uint8_t fa = 0xfa;
			size_t bl = 0;
			bl += put_tlv(body + bl, 0x02, okres, 4);
			bl += put_tlv(body + bl, 0x10, &fa, 1);
			bl += put_tlv(body + bl, 0x11, &echo, 4);
			send_pkt(fd, &src, pkt, build_qmi(pkt, 2, txn, 0x21, body, bl));
			if (known) drop_conn(fd, loc);
		} else {
			logts("msg 0x%02x: ack OK", msg);
			size_t bl = put_tlv(body, 0x02, okres, 4);
			send_pkt(fd, &src, pkt, build_qmi(pkt, 2, txn, msg, body, bl));
		}
	}

	close(fd);
	return 0;
}
