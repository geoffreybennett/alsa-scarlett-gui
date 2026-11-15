// SPDX-FileCopyrightText: 2026 Geoffrey D. Bennett <g@b4.vu>
// SPDX-License-Identifier: GPL-3.0-or-later

#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "remote-mdns.h"

static void drain_main_context_ms(int ms) {
  GMainContext *ctx = g_main_context_default();
  gint64 deadline = g_get_monotonic_time() + (gint64)ms * 1000;
  while (g_get_monotonic_time() < deadline) {
    while (g_main_context_iteration(ctx, FALSE))
      ;
    g_usleep(2000);
  }
}

int main(void) {
  assert(remote_mdns_start("short", 58322, 58323) == NULL);

  const char *pk =
    "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
  gint64 t0 = g_get_monotonic_time();
  struct remote_mdns *mdns = remote_mdns_start(pk, 58322, 58323);
  gint64 t1 = g_get_monotonic_time();

  assert(mdns != NULL);
  assert(strcmp(remote_mdns_get_instance_name(mdns), "fc2-0123456789ab") == 0);
  // Start must return immediately without blocking on D-Bus / Avahi
  assert((t1 - t0) < 100000);

  remote_mdns_stop(mdns);
  drain_main_context_ms(30);

  printf("All remote-mdns async tests passed!\n");
  return 0;
}
