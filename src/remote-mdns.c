// SPDX-FileCopyrightText: 2026 Geoffrey D. Bennett <g@b4.vu>
// SPDX-License-Identifier: GPL-3.0-or-later

#include <gio/gio.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "remote-mdns.h"

#define AVAHI_IF_UNSPEC    (-1)
#define AVAHI_PROTO_INET   0
#define MDNS_DBUS_TIMEOUT  5000

struct remote_mdns {
  int              ref_count;
  bool             stopped;
  GCancellable    *cancellable;
  GDBusConnection *bus;
  char            *group_path;
  char            *pubkey_hex;
  uint16_t         insecure_port;
  uint16_t         secure_port;
  char             instance_name[32];
};

static struct remote_mdns *mdns_ref(struct remote_mdns *mdns) {
  mdns->ref_count++;
  return mdns;
}

static void mdns_unref(struct remote_mdns *mdns) {
  if (!mdns)
    return;
  mdns->ref_count--;
  if (mdns->ref_count > 0)
    return;

  g_clear_object(&mdns->cancellable);
  g_clear_object(&mdns->bus);
  g_free(mdns->group_path);
  g_free(mdns->pubkey_hex);
  g_free(mdns);
}

static GVariant *make_txt_entry(const char *str) {
  return g_variant_new_fixed_array(
    G_VARIANT_TYPE_BYTE,
    str,
    strlen(str),
    sizeof(uint8_t)
  );
}

static void free_entry_group_async(
  GDBusConnection *bus,
  const char      *group_path
) {
  if (!bus || !group_path)
    return;

  g_dbus_connection_call(
    bus,
    "org.freedesktop.Avahi",
    group_path,
    "org.freedesktop.Avahi.EntryGroup",
    "Free",
    NULL,
    NULL,
    G_DBUS_CALL_FLAGS_NONE,
    2000,
    NULL,
    NULL,
    NULL
  );
}

static void abort_or_fail_step(
  struct remote_mdns *mdns,
  const char         *step,
  GError             *err
) {
  if (err && !g_error_matches(err, G_IO_ERROR, G_IO_ERROR_CANCELLED) &&
      !mdns->stopped) {
    g_warning("remote_mdns: %s failed: %s", step, err->message);
  }
  g_clear_error(&err);

  if (mdns->bus && mdns->group_path) {
    free_entry_group_async(mdns->bus, mdns->group_path);
    g_clear_pointer(&mdns->group_path, g_free);
  }
  mdns_unref(mdns);
}

static void on_commit(
  GObject      *source,
  GAsyncResult *res,
  gpointer      user_data
) {
  struct remote_mdns *mdns = user_data;
  GError *err = NULL;
  GVariant *ret = g_dbus_connection_call_finish(
    G_DBUS_CONNECTION(source), res, &err
  );

  if (!ret || mdns->stopped) {
    if (ret)
      g_variant_unref(ret);
    abort_or_fail_step(mdns, "Commit", err);
    return;
  }

  g_variant_unref(ret);
  g_message(
    "remote_mdns: Published '%s' (_ocaws._tcp) insecure=%u secure=%u",
    mdns->instance_name, mdns->insecure_port, mdns->secure_port
  );
  mdns_unref(mdns);
}

static void on_add_subtype(
  GObject      *source,
  GAsyncResult *res,
  gpointer      user_data
) {
  struct remote_mdns *mdns = user_data;
  GError *err = NULL;
  GVariant *ret = g_dbus_connection_call_finish(
    G_DBUS_CONNECTION(source), res, &err
  );

  if (!ret || mdns->stopped) {
    if (ret)
      g_variant_unref(ret);
    abort_or_fail_step(mdns, "AddServiceSubtype", err);
    return;
  }
  g_variant_unref(ret);

  g_dbus_connection_call(
    mdns->bus,
    "org.freedesktop.Avahi",
    mdns->group_path,
    "org.freedesktop.Avahi.EntryGroup",
    "Commit",
    NULL,
    NULL,
    G_DBUS_CALL_FLAGS_NONE,
    MDNS_DBUS_TIMEOUT,
    mdns->cancellable,
    on_commit,
    mdns
  );
}

static void on_add_service(
  GObject      *source,
  GAsyncResult *res,
  gpointer      user_data
) {
  struct remote_mdns *mdns = user_data;
  GError *err = NULL;
  GVariant *ret = g_dbus_connection_call_finish(
    G_DBUS_CONNECTION(source), res, &err
  );

  if (!ret || mdns->stopped) {
    if (ret)
      g_variant_unref(ret);
    abort_or_fail_step(mdns, "AddService", err);
    return;
  }
  g_variant_unref(ret);

  g_dbus_connection_call(
    mdns->bus,
    "org.freedesktop.Avahi",
    mdns->group_path,
    "org.freedesktop.Avahi.EntryGroup",
    "AddServiceSubtype",
    g_variant_new(
      "(iiussss)",
      (gint32)AVAHI_IF_UNSPEC,
      (gint32)AVAHI_PROTO_INET,
      (guint32)0,
      mdns->instance_name,
      "_ocaws._tcp",
      "",
      "_oca-authentication-endpoint._sub._ocaws._tcp"
    ),
    NULL,
    G_DBUS_CALL_FLAGS_NONE,
    MDNS_DBUS_TIMEOUT,
    mdns->cancellable,
    on_add_subtype,
    mdns
  );
}

static void on_entry_group_new(
  GObject      *source,
  GAsyncResult *res,
  gpointer      user_data
) {
  struct remote_mdns *mdns = user_data;
  GError *err = NULL;
  GVariant *ret = g_dbus_connection_call_finish(
    G_DBUS_CONNECTION(source), res, &err
  );

  if (!ret) {
    abort_or_fail_step(mdns, "EntryGroupNew", err);
    return;
  }

  const char *path = NULL;
  g_variant_get(ret, "(&o)", &path);
  mdns->group_path = g_strdup(path);
  g_variant_unref(ret);

  if (mdns->stopped) {
    abort_or_fail_step(mdns, "EntryGroupNew", NULL);
    return;
  }

  // Build exact 3 TXT records expected by Focusrite Control 2 mobile app
  GVariantBuilder txt_builder;
  g_variant_builder_init(&txt_builder, G_VARIANT_TYPE("aay"));

  char *txt_pubkey = g_strdup_printf("publicKey=%s", mdns->pubkey_hex);
  char *txt_sec_port = g_strdup_printf(
    "securePort=%u", (unsigned int)mdns->secure_port
  );

  g_variant_builder_add_value(&txt_builder, make_txt_entry("version=2"));
  g_variant_builder_add_value(&txt_builder, make_txt_entry(txt_pubkey));
  g_variant_builder_add_value(&txt_builder, make_txt_entry(txt_sec_port));

  g_free(txt_pubkey);
  g_free(txt_sec_port);

  g_dbus_connection_call(
    mdns->bus,
    "org.freedesktop.Avahi",
    mdns->group_path,
    "org.freedesktop.Avahi.EntryGroup",
    "AddService",
    g_variant_new(
      "(iiussssqaay)",
      (gint32)AVAHI_IF_UNSPEC,
      (gint32)AVAHI_PROTO_INET,
      (guint32)0,
      mdns->instance_name,
      "_ocaws._tcp",
      "",
      "",
      (guint16)mdns->insecure_port,
      &txt_builder
    ),
    NULL,
    G_DBUS_CALL_FLAGS_NONE,
    MDNS_DBUS_TIMEOUT,
    mdns->cancellable,
    on_add_service,
    mdns
  );
}

static void on_bus_ready(
  GObject      *source,
  GAsyncResult *res,
  gpointer      user_data
) {
  (void)source;
  struct remote_mdns *mdns = user_data;
  GError *err = NULL;
  GDBusConnection *bus = g_bus_get_finish(res, &err);

  if (!bus || mdns->stopped) {
    if (bus)
      g_object_unref(bus);
    abort_or_fail_step(mdns, "Failed to connect to system bus", err);
    return;
  }

  mdns->bus = bus;
  g_dbus_connection_call(
    mdns->bus,
    "org.freedesktop.Avahi",
    "/",
    "org.freedesktop.Avahi.Server",
    "EntryGroupNew",
    NULL,
    G_VARIANT_TYPE("(o)"),
    G_DBUS_CALL_FLAGS_NONE,
    MDNS_DBUS_TIMEOUT,
    mdns->cancellable,
    on_entry_group_new,
    mdns
  );
}

struct remote_mdns *remote_mdns_start(
  const char *pubkey_hex,
  uint16_t    insecure_port,
  uint16_t    secure_port
) {
  if (!pubkey_hex || strlen(pubkey_hex) != 64) {
    g_warning("remote_mdns: Invalid 64-hex public key");
    return NULL;
  }

  struct remote_mdns *mdns = g_malloc0(sizeof(struct remote_mdns));
  mdns->ref_count = 1;
  mdns->cancellable = g_cancellable_new();
  mdns->pubkey_hex = g_strdup(pubkey_hex);
  mdns->insecure_port = insecure_port;
  mdns->secure_port = secure_port;
  snprintf(mdns->instance_name, sizeof(mdns->instance_name),
           "fc2-%.12s", pubkey_hex);

  g_bus_get(G_BUS_TYPE_SYSTEM, mdns->cancellable, on_bus_ready, mdns_ref(mdns));
  return mdns;
}

const char *remote_mdns_get_instance_name(const struct remote_mdns *mdns) {
  return mdns ? mdns->instance_name : "";
}

void remote_mdns_stop(struct remote_mdns *mdns) {
  if (!mdns)
    return;

  mdns->stopped = true;
  if (mdns->cancellable)
    g_cancellable_cancel(mdns->cancellable);

  if (mdns->bus && mdns->group_path) {
    free_entry_group_async(mdns->bus, mdns->group_path);
    g_clear_pointer(&mdns->group_path, g_free);
  }

  mdns_unref(mdns);
}
