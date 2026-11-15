// SPDX-FileCopyrightText: 2026 Geoffrey D. Bennett <g@b4.vu>
// SPDX-License-Identifier: GPL-3.0-or-later

#include <arpa/inet.h>
#include <assert.h>
#include <dlfcn.h>
#include <errno.h>
#include <gio/gio.h>
#include <glib.h>
#include <glib/gstdio.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "alsa.h"
#include "dialog-pairing-qr.h"
#include "optional-state.h"
#include "remote-crypto.h"
#include "remote-mdns.h"
#include "remote-oca.h"
#include "remote-server.h"

// Minimal ALSA / UI / mDNS stubs for headless protocol testing
long alsa_get_elem_value(struct alsa_elem *elem) {
  return elem ? elem->value : 0;
}

void alsa_set_elem_value(struct alsa_elem *elem, long value) {
  if (elem)
    elem->value = value;
}

int alsa_get_item_count(struct alsa_elem *elem) {
  return elem ? elem->item_count : 0;
}

char *alsa_get_item_name(struct alsa_elem *elem, int item) {
  if (!elem || !elem->item_names || item < 0 || item >= elem->item_count)
    return NULL;
  return g_strdup(elem->item_names[item]);
}

long *alsa_get_elem_int_values(struct alsa_elem *elem) {
  (void)elem;
  return NULL;
}

struct alsa_elem *get_elem_by_name(GPtrArray *elems, const char *name) {
  (void)elems;
  (void)name;
  return NULL;
}

struct alsa_elem *get_elem_by_prefix(GPtrArray *elems, const char *prefix) {
  (void)elems;
  (void)prefix;
  return NULL;
}

int linear_value_to_cdb(
  int value, int min_val, int max_val, int min_cdB, int max_cdB
) {
  (void)value;
  (void)min_val;
  (void)max_val;
  (void)max_cdB;
  return min_cdB;
}

int cdb_to_linear_value(
  int cdB, int min_val, int max_val, int min_cdB, int max_cdB
) {
  (void)cdB;
  (void)max_val;
  (void)min_cdB;
  (void)max_cdB;
  return min_val;
}

double get_routing_src_level_db(
  struct alsa_card *card, struct routing_src *r_src
) {
  (void)card;
  (void)r_src;
  return -80.0;
}

void dialog_pairing_qr_show(GtkWindow *parent, struct remote_server *server) {
  (void)parent;
  (void)server;
}

void dialog_pairing_qr_close_for_server(struct remote_server *server) {
  (void)server;
}

struct remote_mdns *remote_mdns_start(
  const char *pubkey_hex, uint16_t insecure_port, uint16_t secure_port
) {
  (void)pubkey_hex;
  (void)insecure_port;
  (void)secure_port;
  return NULL;
}

void remote_mdns_stop(struct remote_mdns *mdns) {
  (void)mdns;
}

const char *remote_mdns_get_instance_name(const struct remote_mdns *mdns) {
  (void)mdns;
  return "";
}

// libsodium client-side helpers via dlopen
typedef int (*fn_kx_client_keys)(
  uint8_t rx[32], uint8_t tx[32],
  const uint8_t client_pk[32], const uint8_t client_sk[32],
  const uint8_t server_pk[32]
);
typedef int (*fn_box_open_easy)(
  uint8_t *m, const uint8_t *c, unsigned long long clen,
  const uint8_t *n, const uint8_t *pk, const uint8_t *sk
);
typedef int (*fn_box_easy)(
  uint8_t *c, const uint8_t *m, unsigned long long mlen,
  const uint8_t *n, const uint8_t *pk, const uint8_t *sk
);

static fn_kx_client_keys  g_kx_client_keys;
static fn_box_open_easy   g_box_open_easy;
static fn_box_easy        g_box_easy;

static void init_client_crypto(void) {
  void *h = dlopen("libsodium.so.26", RTLD_LAZY | RTLD_LOCAL);
  if (!h)
    h = dlopen("libsodium.so.23", RTLD_LAZY | RTLD_LOCAL);
  if (!h)
    h = dlopen("libsodium.so", RTLD_LAZY | RTLD_LOCAL);
  assert(h != NULL);
  g_kx_client_keys = (fn_kx_client_keys)dlsym(h, "crypto_kx_client_session_keys");
  g_box_open_easy = (fn_box_open_easy)dlsym(h, "crypto_box_open_easy");
  g_box_easy = (fn_box_easy)dlsym(h, "crypto_box_easy");
  assert(g_kx_client_keys && g_box_open_easy && g_box_easy);
}

static void pump_ms(int ms) {
  gint64 end = g_get_monotonic_time() + (gint64)ms * 1000;
  while (g_get_monotonic_time() < end) {
    while (g_main_context_pending(NULL))
      g_main_context_iteration(NULL, FALSE);
    g_usleep(1000);
  }
  while (g_main_context_pending(NULL))
    g_main_context_iteration(NULL, FALSE);
}

static int tcp_connect_loopback(uint16_t port) {
  int fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
  assert(fd >= 0);

  struct sockaddr_in sin = {
    .sin_family = AF_INET,
    .sin_port = htons(port)
  };
  sin.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

  int rc = connect(fd, (struct sockaddr *)&sin, sizeof(sin));
  assert(rc == 0 || errno == EINPROGRESS);

  for (int i = 0; i < 100; i++) {
    pump_ms(2);
    int err = 0;
    socklen_t elen = sizeof(err);
    getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &elen);
    if (err == 0) {
      struct pollfd pfd = { .fd = fd, .events = POLLOUT };
      if (poll(&pfd, 1, 0) > 0)
        return fd;
    }
  }
  assert(0 && "TCP connect timed out");
  return -1;
}

static bool tcp_send_all(int fd, const void *data, size_t len) {
  const uint8_t *p = data;
  size_t off = 0;
  for (int i = 0; i < 400 && off < len; i++) {
    ssize_t n = send(fd, p + off, len - off, MSG_NOSIGNAL);
    if (n > 0) {
      off += (size_t)n;
      continue;
    }
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
      pump_ms(1);
      continue;
    }
    return false;
  }
  pump_ms(5);
  return off == len;
}

static gssize tcp_recv_some(
  int fd, uint8_t *buf, size_t cap, int wait_ms, bool *closed_out
) {
  size_t total = 0;
  bool closed = false;
  int steps = wait_ms / 2;
  if (steps < 1)
    steps = 1;

  for (int i = 0; i < steps; i++) {
    pump_ms(2);
    for (;;) {
      ssize_t n = recv(fd, buf + total, cap - total, 0);
      if (n > 0) {
        total += (size_t)n;
        if (total == cap)
          break;
        continue;
      }
      if (n == 0) {
        closed = true;
        break;
      }
      if (errno == EAGAIN || errno == EWOULDBLOCK)
        break;
      closed = true;
      break;
    }
    if (closed || total == cap)
      break;
  }

  if (closed_out)
    *closed_out = closed;
  return (gssize)total;
}

static char *ws_handshake(
  uint16_t port, const char *path, const char *origin,
  int *fd_out, GByteArray **leftover_out
) {
  int fd = tcp_connect_loopback(port);
  GString *req = g_string_new("");
  g_string_append_printf(
    req,
    "GET %s HTTP/1.1\r\n"
    "Host: 127.0.0.1:%u\r\n"
    "Upgrade: websocket\r\n"
    "Connection: Upgrade\r\n"
    "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
    "Sec-WebSocket-Version: 13\r\n",
    path, port
  );
  if (origin)
    g_string_append_printf(req, "Origin: %s\r\n", origin);
  g_string_append(req, "\r\n");

  assert(tcp_send_all(fd, req->str, req->len));
  g_string_free(req, TRUE);

  uint8_t buf[8192];
  size_t got = 0;
  bool closed = false;
  const char *hdr_end = NULL;

  for (int i = 0; i < 100 && !hdr_end && !closed && got < sizeof(buf) - 1; i++) {
    gssize n = tcp_recv_some(fd, buf + got, sizeof(buf) - 1 - got, 10, &closed);
    if (n > 0)
      got += (size_t)n;
    buf[got] = '\0';
    hdr_end = strstr((const char *)buf, "\r\n\r\n");
  }

  if (!hdr_end) {
    close(fd);
    if (fd_out)
      *fd_out = -1;
    return g_strndup((const char *)buf, got);
  }

  size_t hdr_len = (size_t)(hdr_end - (const char *)buf) + 4;
  char *hdrs = g_strndup((const char *)buf, hdr_len);
  if (leftover_out) {
    *leftover_out = g_byte_array_new();
    if (got > hdr_len)
      g_byte_array_append(*leftover_out, buf + hdr_len, (guint)(got - hdr_len));
  }
  if (fd_out)
    *fd_out = fd;
  else
    close(fd);
  return hdrs;
}

static bool ws_send_masked(
  int fd, uint8_t b0, const uint8_t *payload, size_t len
) {
  GByteArray *pkt = g_byte_array_new();
  g_byte_array_append(pkt, &b0, 1);

  if (len <= 125) {
    uint8_t b1 = 0x80 | (uint8_t)len;
    g_byte_array_append(pkt, &b1, 1);
  } else if (len <= 65535) {
    uint8_t b1 = 0x80 | 126;
    uint16_t l16 = GUINT16_TO_BE((uint16_t)len);
    g_byte_array_append(pkt, &b1, 1);
    g_byte_array_append(pkt, (const uint8_t *)&l16, 2);
  } else {
    uint8_t b1 = 0x80 | 127;
    uint64_t l64 = GUINT64_TO_BE((uint64_t)len);
    g_byte_array_append(pkt, &b1, 1);
    g_byte_array_append(pkt, (const uint8_t *)&l64, 8);
  }

  uint8_t mask[4] = { 0x12, 0x34, 0x56, 0x78 };
  g_byte_array_append(pkt, mask, 4);
  if (len > 0) {
    uint8_t *masked = g_malloc(len);
    for (size_t i = 0; i < len; i++)
      masked[i] = payload[i] ^ mask[i & 3];
    g_byte_array_append(pkt, masked, (guint)len);
    g_free(masked);
  }

  bool ok = tcp_send_all(fd, pkt->data, pkt->len);
  g_byte_array_unref(pkt);
  return ok;
}

static bool ws_read_frames(
  int fd, GByteArray *rx, int wait_ms,
  uint8_t *out_opcode, GByteArray *out_payload, bool *closed_out
) {
  for (int attempt = 0; attempt < 15; attempt++) {
    if (rx->len >= 2) {
      uint8_t b0 = rx->data[0];
      uint8_t b1 = rx->data[1];
      size_t plen = b1 & 0x7F;
      size_t hlen = 2;
      if (plen == 126 && rx->len >= 4) {
        uint16_t l16;
        memcpy(&l16, rx->data + 2, 2);
        plen = GUINT16_FROM_BE(l16);
        hlen = 4;
      } else if (plen == 127 && rx->len >= 10) {
        uint64_t l64;
        memcpy(&l64, rx->data + 2, 8);
        plen = (size_t)GUINT64_FROM_BE(l64);
        hlen = 10;
      }
      if (hlen <= rx->len && rx->len >= hlen + plen) {
        if (out_opcode)
          *out_opcode = b0 & 0x0F;
        if (out_payload) {
          g_byte_array_set_size(out_payload, 0);
          if (plen > 0)
            g_byte_array_append(out_payload, rx->data + hlen, (guint)plen);
        }
        g_byte_array_remove_range(rx, 0, (guint)(hlen + plen));
        return true;
      }
    }

    uint8_t tmp[4096];
    bool closed = false;
    gssize n = tcp_recv_some(fd, tmp, sizeof(tmp), wait_ms / 10 + 4, &closed);
    if (n > 0)
      g_byte_array_append(rx, tmp, (guint)n);
    if (closed_out)
      *closed_out = closed;
    if (closed && rx->len < 2)
      return false;
  }
  return false;
}

static GByteArray *build_oca_cmd_rrq(
  uint32_t handle, uint32_t ono, uint16_t def_level, uint16_t method_idx,
  uint8_t pcount, const uint8_t *params, size_t plen
) {
  GByteArray *pdu = g_byte_array_new();
  uint32_t msg_size = (uint32_t)(17 + plen);
  uint32_t pdu_size = 7 + 2 + msg_size;

  uint8_t hdr[10] = {
    OCA_SYNC_BYTE,
    0x00, 0x01,
    0, 0, 0, 0,
    OCA_PDU_COMMAND_RRQ,
    0x00, 0x01
  };
  uint32_t pdu_be = GUINT32_TO_BE(pdu_size);
  memcpy(hdr + 3, &pdu_be, 4);
  g_byte_array_append(pdu, hdr, sizeof(hdr));

  uint8_t mhdr[17];
  uint32_t ms_be = GUINT32_TO_BE(msg_size);
  uint32_t h_be = GUINT32_TO_BE(handle);
  uint32_t ono_be = GUINT32_TO_BE(ono);
  uint16_t dl_be = GUINT16_TO_BE(def_level);
  uint16_t mi_be = GUINT16_TO_BE(method_idx);
  memcpy(mhdr + 0, &ms_be, 4);
  memcpy(mhdr + 4, &h_be, 4);
  memcpy(mhdr + 8, &ono_be, 4);
  memcpy(mhdr + 12, &dl_be, 2);
  memcpy(mhdr + 14, &mi_be, 2);
  mhdr[16] = pcount;
  g_byte_array_append(pdu, mhdr, sizeof(mhdr));
  if (plen > 0)
    g_byte_array_append(pdu, params, (guint)plen);
  return pdu;
}

static void oca_append_blob(GByteArray *buf, const uint8_t *data, uint16_t len) {
  uint16_t lbe = GUINT16_TO_BE(len);
  g_byte_array_append(buf, (const uint8_t *)&lbe, 2);
  if (len > 0)
    g_byte_array_append(buf, data, len);
}

static bool verify_non_wildcard_listen(uint16_t port) {
  static const char *const paths[] = { "/proc/net/tcp", "/proc/net/tcp6" };
  bool found_specific = false;
  bool found_wildcard = false;

  for (size_t i = 0; i < G_N_ELEMENTS(paths); i++) {
    FILE *f = fopen(paths[i], "r");
    if (!f)
      continue;
    char line[512];
    if (!fgets(line, sizeof(line), f)) {
      fclose(f);
      continue;
    }
    while (fgets(line, sizeof(line), f)) {
      char addr_hex[65] = {0};
      unsigned int p = 0, st = 0;
      if (sscanf(line, "%*d: %64[^:]:%x %*[^ ] %x", addr_hex, &p, &st) == 3 &&
          p == port && st == 0x0A) {
        if (strcmp(addr_hex, "00000000") == 0 ||
            strcmp(addr_hex, "00000000000000000000000000000000") == 0)
          found_wildcard = true;
        else
          found_specific = true;
      }
    }
    fclose(f);
  }
  return found_specific && !found_wildcard;
}

int main(void) {
  init_client_crypto();
  assert(remote_crypto_init());

  char *tmpdir = g_dir_make_tmp("scarlett-remote-test-XXXXXX", NULL);
  assert(tmpdir != NULL);
  assert(g_setenv("XDG_CONFIG_HOME", tmpdir, TRUE));

  struct alsa_card card = {
    .serial = "REMOTE01",
    .name = "Scarlett 2i2 4th Gen Test"
  };

  // Legacy config key remote_auto_approve=true MUST be ignored cleanly
  optional_state_save(&card, CONFIG_SECTION_DEVICE, "remote_auto_approve", "true");
  pump_ms(150);

  struct remote_server *server = remote_server_create(&card);
  assert(server != NULL);
  int fails = 0;

  // 0a. Default bind MUST NOT listen on wildcard 0.0.0.0 or ::
  assert(remote_server_start(server, 59150));
  if (!verify_non_wildcard_listen(remote_server_get_port(server)) ||
      !verify_non_wildcard_listen(remote_server_get_secure_port(server))) {
    fprintf(stderr, "FAIL: default remote server bound wildcard 0.0.0.0 or ::\n");
    fails++;
  }
  remote_server_stop(server);

  // Use explicit loopback binding for deterministic local protocol tests
  remote_server_set_bind_address(server, "127.0.0.1");
  assert(remote_server_start(server, 59100));
  uint16_t insec_port = remote_server_get_port(server);
  uint16_t sec_port = remote_server_get_secure_port(server);

  // 1. Browser / CSWSH origins must be rejected with 403 Forbidden, while
  // native mobile/desktop WebView localhost origins must be accepted
  static const char *const bad_origins[] = {
    "https://evil.example",
    "null",
    "http://localhost:3000",
    "http://127.0.0.1",
    "file://",
    "http://localhost\r\nOrigin: https://evil.example",
  };
  for (size_t i = 0; i < sizeof(bad_origins) / sizeof(bad_origins[0]); i++) {
    char *resp = ws_handshake(insec_port, "/", bad_origins[i], NULL, NULL);
    if (strstr(resp, "101 Switching Protocols") != NULL ||
        strstr(resp, "403 Forbidden") == NULL) {
      fprintf(
        stderr, "FAIL: CSWSH origin '%s' expected 403 Forbidden, got: %s\n",
        bad_origins[i], resp
      );
      fails++;
    }
    g_free(resp);
  }

  static const char *const good_origins[] = {
    "http://localhost",
    "https://localhost",
    "capacitor://localhost",
    "ionic://localhost",
  };
  for (size_t i = 0; i < sizeof(good_origins) / sizeof(good_origins[0]); i++) {
    char *resp = ws_handshake(insec_port, "/", good_origins[i], NULL, NULL);
    if (strstr(resp, "101 Switching Protocols") == NULL) {
      fprintf(
        stderr, "FAIL: WebView origin '%s' expected 101 Switching Protocols, got: %s\n",
        good_origins[i], resp
      );
      fails++;
    }
    g_free(resp);
  }

  // 2a. RFC 6455 control frame > 125 bytes (200B Ping) must close connection
  int fd = -1;
  GByteArray *rx = NULL;
  char *resp = ws_handshake(insec_port, "/", NULL, &fd, &rx);
  assert(strstr(resp, "101 Switching Protocols") != NULL);
  g_free(resp);

  uint8_t big_ping[200];
  memset(big_ping, 'P', sizeof(big_ping));
  ws_send_masked(fd, 0x89, big_ping, sizeof(big_ping));
  uint8_t op = 0;
  GByteArray *payload = g_byte_array_new();
  bool closed = false;
  if (ws_read_frames(fd, rx, 100, &op, payload, &closed) && op == 0x0A) {
    fprintf(stderr, "FAIL: server echoed 200-byte Ping instead of rejecting\n");
    fails++;
  }
  close(fd);
  g_byte_array_unref(rx);

  // 2b. Fragmented !fin WebSocket frames exceeding 2 MiB must close connection
  resp = ws_handshake(insec_port, "/", NULL, &fd, &rx);
  assert(strstr(resp, "101 Switching Protocols") != NULL);
  g_free(resp);
  uint8_t *chunk = g_malloc0(1536 * 1024);
  ws_send_masked(fd, 0x02, chunk, 1536 * 1024);
  ws_send_masked(fd, 0x00, chunk, 1536 * 1024);
  g_free(chunk);
  pump_ms(30);
  uint8_t probe[16];
  closed = false;
  tcp_recv_some(fd, probe, sizeof(probe), 30, &closed);
  if (!closed && ws_send_masked(fd, 0x89, (const uint8_t *)"hi", 2) &&
      ws_read_frames(fd, rx, 60, &op, payload, &closed) && op == 0x0A) {
    fprintf(stderr, "FAIL: server accepted >2 MiB fragmented WebSocket message\n");
    fails++;
  }
  close(fd);
  g_byte_array_unref(rx);

  // 2c. Concurrent connection cap (16 active max, 17th rejected)
  int flood_fds[16];
  GByteArray *flood_rx[16];
  for (int i = 0; i < 16; i++) {
    flood_fds[i] = -1;
    flood_rx[i] = NULL;
    char *r = ws_handshake(insec_port, "/", NULL, &flood_fds[i], &flood_rx[i]);
    if (strstr(r, "101 Switching Protocols") == NULL) {
      fprintf(stderr, "FAIL: failed opening valid client %d of 16\n", i + 1);
      fails++;
    }
    g_free(r);
  }
  char *extra = ws_handshake(insec_port, "/", NULL, NULL, NULL);
  if (strstr(extra, "101 Switching Protocols") != NULL) {
    fprintf(stderr, "FAIL: server accepted 17th concurrent client above cap\n");
    fails++;
  }
  g_free(extra);
  for (int i = 0; i < 16; i++) {
    if (flood_fds[i] >= 0)
      close(flood_fds[i]);
    if (flood_rx[i])
      g_byte_array_unref(flood_rx[i]);
  }
  pump_ms(30);

  // 2d. OCA subscription limit & context length cap on insecure port
  resp = ws_handshake(insec_port, "/", NULL, &fd, &rx);
  assert(strstr(resp, "101 Switching Protocols") != NULL);
  g_free(resp);
  bool sub_limited = false;
  for (uint32_t i = 0; i < 300; i++) {
    GByteArray *p = g_byte_array_new();
    uint32_t emit = GUINT32_TO_BE(14);
    uint16_t evl = GUINT16_TO_BE(1);
    uint16_t evi = GUINT16_TO_BE(1);
    uint32_t sono = GUINT32_TO_BE(9000 + i);
    uint16_t sl = GUINT16_TO_BE(1);
    uint16_t si = GUINT16_TO_BE(1);
    g_byte_array_append(p, (const uint8_t *)&emit, 4);
    g_byte_array_append(p, (const uint8_t *)&evl, 2);
    g_byte_array_append(p, (const uint8_t *)&evi, 2);
    g_byte_array_append(p, (const uint8_t *)&sono, 4);
    g_byte_array_append(p, (const uint8_t *)&sl, 2);
    g_byte_array_append(p, (const uint8_t *)&si, 2);
    oca_append_blob(p, (const uint8_t *)"ctx", 3);
    GByteArray *cmd = build_oca_cmd_rrq(100 + i, 4, 3, 1, 5, p->data, p->len);
    g_byte_array_unref(p);
    assert(ws_send_masked(fd, 0x82, cmd->data, cmd->len));
    g_byte_array_unref(cmd);

    if (ws_read_frames(fd, rx, 100, &op, payload, &closed) &&
        payload->len >= 19) {
      uint8_t status = payload->data[18];
      if (status != 0) {
        sub_limited = true;
        break;
      }
    }
  }
  close(fd);
  g_byte_array_unref(rx);
  if (!sub_limited) {
    fprintf(stderr, "FAIL: server allowed 300 OCA subscriptions without limit\n");
    fails++;
  }

  // 3. Pairing flow: scanning + cancel must NOT trust client or retain pending state
  uint8_t client_pk[32], client_sk[32];
  assert(remote_crypto_kx_keypair(client_pk, client_sk));
  char client_pk_hex[65];
  remote_bin2hex(client_pk, 32, client_pk_hex);

  resp = ws_handshake(insec_port, "/", NULL, &fd, &rx);
  assert(strstr(resp, "101 Switching Protocols") != NULL);
  g_free(resp);

  GByteArray *req_params = g_byte_array_new();
  oca_append_blob(req_params, client_pk, 32);
  oca_append_blob(req_params, (const uint8_t *)"TestPhone", 9);
  GByteArray *req_cmd = build_oca_cmd_rrq(1, 14, 3, 1, 2, req_params->data, req_params->len);
  g_byte_array_unref(req_params);
  assert(ws_send_masked(fd, 0x82, req_cmd->data, req_cmd->len));
  g_byte_array_unref(req_cmd);

  assert(ws_read_frames(fd, rx, 200, &op, payload, &closed));
  if (!remote_server_has_pending_pairing(server) ||
      remote_server_is_qr_scanning(server)) {
    fprintf(
      stderr,
      "FAIL: new client must start pending desktop approval even if legacy "
      "remote_auto_approve=true\n"
    );
    fails++;
  }
  char sec_path[80];
  snprintf(sec_path, sizeof(sec_path), "/%s", client_pk_hex);
  char *premature_sec = ws_handshake(sec_port, sec_path, NULL, NULL, NULL);
  if (strstr(premature_sec, "101 Switching Protocols") != NULL ||
      strstr(premature_sec, "403 Forbidden") == NULL) {
    fprintf(stderr, "FAIL: unverified client bypassed QR onto secure port\n");
    fails++;
  }
  g_free(premature_sec);

  remote_server_begin_qr_scanning(server);
  remote_server_cancel_pending_pairing(server);

  if (remote_server_has_pending_pairing(server) ||
      remote_server_get_pending_client_name(server) != NULL ||
      remote_server_get_pending_qr_payload(server) != NULL) {
    fprintf(stderr, "FAIL: canceled QR pairing retained stale pending state\n");
    fails++;
  }

  char *unauth_sec = ws_handshake(sec_port, sec_path, NULL, NULL, NULL);
  if (strstr(unauth_sec, "101 Switching Protocols") != NULL ||
      strstr(unauth_sec, "403 Forbidden") == NULL) {
    fprintf(stderr, "FAIL: unscanned/canceled client allowed onto secure port\n");
    fails++;
  }
  g_free(unauth_sec);

  // Now complete real QR pairing via SendQRData
  req_params = g_byte_array_new();
  oca_append_blob(req_params, client_pk, 32);
  oca_append_blob(req_params, (const uint8_t *)"TestPhone", 9);
  req_cmd = build_oca_cmd_rrq(2, 14, 3, 1, 2, req_params->data, req_params->len);
  g_byte_array_unref(req_params);
  assert(ws_send_masked(fd, 0x82, req_cmd->data, req_cmd->len));
  g_byte_array_unref(req_cmd);
  assert(ws_read_frames(fd, rx, 200, &op, payload, &closed));
  remote_server_begin_qr_scanning(server);

  const char *qr_hex = remote_server_get_pending_qr_payload(server);
  assert(qr_hex && strlen(qr_hex) == 128);
  uint8_t qr_raw[64], server_pk[32];
  assert(remote_hex2bin(qr_hex, 128, qr_raw, 64));
  assert(remote_hex2bin(remote_server_get_public_key_hex(server), 64, server_pk, 32));

  uint8_t qr_secret[24], qr_resp[64];
  assert(g_box_open_easy(qr_secret, qr_raw + 24, 40, qr_raw, server_pk, client_sk) == 0);
  remote_crypto_randombytes(qr_resp, 24);
  assert(g_box_easy(qr_resp + 24, qr_secret, 24, qr_resp, server_pk, client_sk) == 0);

  GByteArray *qr_params = g_byte_array_new();
  oca_append_blob(qr_params, qr_resp, 64);
  GByteArray *qr_cmd = build_oca_cmd_rrq(3, 14, 3, 2, 1, qr_params->data, qr_params->len);
  g_byte_array_unref(qr_params);
  assert(ws_send_masked(fd, 0x82, qr_cmd->data, qr_cmd->len));
  g_byte_array_unref(qr_cmd);
  assert(ws_read_frames(fd, rx, 200, &op, payload, &closed));
  close(fd);
  g_byte_array_unref(rx);

  // 4. Parallel & close-then-relay reflection attacks must BOTH fail
  int fdA = -1, fdB = -1;
  GByteArray *rxA = NULL, *rxB = NULL;
  char *rA = ws_handshake(sec_port, sec_path, NULL, &fdA, &rxA);
  char *rB = ws_handshake(sec_port, sec_path, NULL, &fdB, &rxB);
  assert(strstr(rA, "101 Switching Protocols") != NULL);
  assert(strstr(rB, "101 Switching Protocols") != NULL);
  g_free(rA);
  g_free(rB);

  GByteArray *hdrA = g_byte_array_new(), *chalA = g_byte_array_new();
  GByteArray *hdrB = g_byte_array_new(), *chalB = g_byte_array_new();
  assert(ws_read_frames(fdA, rxA, 200, &op, hdrA, &closed) && hdrA->len == 24);
  assert(ws_read_frames(fdA, rxA, 200, &op, chalA, &closed) && chalA->len > 2);
  assert(ws_read_frames(fdB, rxB, 200, &op, hdrB, &closed) && hdrB->len == 24);
  assert(ws_read_frames(fdB, rxB, 200, &op, chalB, &closed) && chalB->len > 2);

  // 4a. Parallel relay B's header + challenge into A
  GByteArray *relay_to_A = g_byte_array_new();
  g_byte_array_append(relay_to_A, hdrB->data, hdrB->len);
  g_byte_array_append(relay_to_A, chalB->data, chalB->len);
  ws_send_masked(fdA, 0x82, relay_to_A->data, relay_to_A->len);
  g_byte_array_unref(relay_to_A);

  GByteArray *echoA = g_byte_array_new();
  if (ws_read_frames(fdA, rxA, 150, &op, echoA, &closed)) {
    GByteArray *relay_to_B = g_byte_array_new();
    g_byte_array_append(relay_to_B, hdrA->data, hdrA->len);
    g_byte_array_append(relay_to_B, chalA->data, chalA->len);
    g_byte_array_append(relay_to_B, echoA->data, echoA->len);
    ws_send_masked(fdB, 0x82, relay_to_B->data, relay_to_B->len);
    g_byte_array_unref(relay_to_B);
    pump_ms(50);
  }
  g_byte_array_unref(echoA);

  if (remote_server_get_connected_client_count(server) > 0) {
    fprintf(stderr, "FAIL: parallel reflection attack authenticated client B without client_sk!\n");
    fails++;
  }
  close(fdA);
  close(fdB);
  g_byte_array_unref(rxA);
  g_byte_array_unref(rxB);
  pump_ms(30);

  // 4b. Close-then-relay using captured header/challenge from closed A into fresh C
  int fdC = -1;
  GByteArray *rxC = NULL;
  char *rC = ws_handshake(sec_port, sec_path, NULL, &fdC, &rxC);
  assert(strstr(rC, "101 Switching Protocols") != NULL);
  g_free(rC);
  GByteArray *hdrC = g_byte_array_new(), *chalC = g_byte_array_new();
  assert(ws_read_frames(fdC, rxC, 200, &op, hdrC, &closed) && hdrC->len == 24);
  assert(ws_read_frames(fdC, rxC, 200, &op, chalC, &closed) && chalC->len > 2);

  GByteArray *replay_to_C = g_byte_array_new();
  g_byte_array_append(replay_to_C, hdrA->data, hdrA->len);
  g_byte_array_append(replay_to_C, chalA->data, chalA->len);
  ws_send_masked(fdC, 0x82, replay_to_C->data, replay_to_C->len);
  g_byte_array_unref(replay_to_C);
  GByteArray *echoC = g_byte_array_new();
  if (ws_read_frames(fdC, rxC, 100, &op, echoC, &closed) && echoC->len > 0) {
    fprintf(stderr, "FAIL: server reflected closed connection A header/challenge on fresh C!\n");
    fails++;
  }
  g_byte_array_unref(echoC);
  close(fdC);
  g_byte_array_unref(rxC);
  g_byte_array_unref(hdrC);
  g_byte_array_unref(chalC);
  g_byte_array_unref(hdrA);
  g_byte_array_unref(chalA);
  g_byte_array_unref(hdrB);
  g_byte_array_unref(chalB);

  // 5. Verify legitimate client auth works end-to-end
  int fdL = -1;
  GByteArray *rxL = NULL;
  char *rL = ws_handshake(sec_port, sec_path, NULL, &fdL, &rxL);
  assert(strstr(rL, "101 Switching Protocols") != NULL);
  g_free(rL);

  GByteArray *hdrL = g_byte_array_new(), *chalL = g_byte_array_new();
  assert(ws_read_frames(fdL, rxL, 200, &op, hdrL, &closed) && hdrL->len == 24);
  assert(ws_read_frames(fdL, rxL, 200, &op, chalL, &closed) && chalL->len > 2);

  uint8_t c_rx[32], c_tx[32];
  assert(g_kx_client_keys(c_rx, c_tx, client_pk, client_sk, server_pk) == 0);
  struct remote_secretstream_state s_pull, s_push;
  assert(remote_crypto_stream_init_pull(&s_pull, hdrL->data, c_rx));

  uint16_t clen_be;
  memcpy(&clen_be, chalL->data, 2);
  uint16_t clen = GUINT16_FROM_BE(clen_be);
  assert(2 + clen <= chalL->len);
  uint8_t srv_chal[32];
  size_t spl = 0;
  assert(remote_crypto_stream_pull(&s_pull, srv_chal, &spl, chalL->data + 2, clen));
  assert(spl == 32);

  uint8_t chdr[24], cchal[32];
  remote_crypto_randombytes(cchal, 32);
  assert(remote_crypto_stream_init_push(&s_push, chdr, c_rx));
  uint8_t c_out[2 + 32 + 17];
  size_t c_clen = 0;
  assert(remote_crypto_stream_push(&s_push, c_out + 2, &c_clen, cchal, 32));
  uint16_t c16 = GUINT16_TO_BE((uint16_t)c_clen);
  memcpy(c_out, &c16, 2);

  GByteArray *msg1 = g_byte_array_new();
  g_byte_array_append(msg1, chdr, 24);
  g_byte_array_append(msg1, c_out, 2 + c_clen);
  assert(ws_send_masked(fdL, 0x82, msg1->data, msg1->len));
  g_byte_array_unref(msg1);

  assert(ws_read_frames(fdL, rxL, 200, &op, payload, &closed) && payload->len > 2);
  memcpy(&clen_be, payload->data, 2);
  clen = GUINT16_FROM_BE(clen_be);
  uint8_t echoed[32];
  assert(remote_crypto_stream_pull(&s_pull, echoed, &spl, payload->data + 2, clen));
  assert(spl == 32 && memcmp(echoed, cchal, 32) == 0);

  assert(remote_crypto_stream_push(&s_push, c_out + 2, &c_clen, srv_chal, 32));
  c16 = GUINT16_TO_BE((uint16_t)c_clen);
  memcpy(c_out, &c16, 2);
  assert(ws_send_masked(fdL, 0x82, c_out, 2 + c_clen));
  pump_ms(50);
  assert(remote_server_get_connected_client_count(server) == 1);

  close(fdL);
  g_byte_array_unref(rxL);
  g_byte_array_unref(hdrL);
  g_byte_array_unref(chalL);
  g_byte_array_unref(payload);

  // Drain debounced optional_state writes and clean up
  pump_ms(150);
  remote_server_free(server);
  optional_state_remove("REMOTE01");
  char *cdir = g_build_filename(tmpdir, "alsa-scarlett-gui", NULL);
  g_rmdir(cdir);
  g_rmdir(tmpdir);
  g_free(cdir);
  g_free(tmpdir);

  if (fails > 0) {
    fprintf(stderr, "FAIL COUNT: %d\n", fails);
    return 1;
  }
  printf("All remote-server security tests passed!\n");
  return 0;
}
