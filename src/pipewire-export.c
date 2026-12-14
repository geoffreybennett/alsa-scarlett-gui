// SPDX-FileCopyrightText: 2026 Julien Mary <julien@quackkiller.com>
// SPDX-License-Identifier: GPL-3.0-or-later

#include <glib.h>
#include <glib/gstdio.h>
#include <stdio.h>
#include <string.h>

#include "pipewire-export.h"
#include "custom-names.h"
#include "stereo-link.h"
#include "window-routing.h"

// Name exported for a PCM channel that is not routed anywhere
#define UNUSED_NAME "(unused)"

// Get the name for a routing source, considering stereo link.
// If linked, uses pair name + L/R suffix.
// Returns newly allocated string.
static char *get_src_export_name(struct routing_src *src) {
  if (is_src_linked(src)) {
    // Get the left channel of the pair
    struct routing_src *left = is_src_left_channel(src) ? src : src->partner;
    char *pair_name = get_src_pair_display_name(left);

    char *name;
    if (is_src_left_channel(src))
      name = g_strdup_printf("%s L", pair_name);
    else
      name = g_strdup_printf("%s R", pair_name);

    g_free(pair_name);
    return name;
  }

  return g_strdup(src->display_name ? src->display_name : src->name);
}

// Get the name for a routing sink, considering stereo link.
// If linked, uses pair name + L/R suffix.
// Returns newly allocated string.
static char *get_snk_export_name(struct routing_snk *snk) {
  if (is_snk_linked(snk)) {
    // Get the left channel of the pair
    struct routing_snk *left = is_snk_left_channel(snk) ? snk : snk->partner;
    char *pair_name = get_snk_pair_display_name(left);

    char *name;
    if (is_snk_left_channel(snk))
      name = g_strdup_printf("%s L", pair_name);
    else
      name = g_strdup_printf("%s R", pair_name);

    g_free(pair_name);
    return name;
  }

  return g_strdup(snk->display_name ? snk->display_name : snk->elem->name);
}

// Does this (optional, simulated) text element hold a non-empty name?
static gboolean elem_has_text(struct alsa_elem *elem) {
  if (!elem)
    return FALSE;

  size_t size;
  const void *bytes = alsa_get_elem_bytes(elem, &size);

  if (!bytes || size == 0)
    return FALSE;

  size_t len = strnlen((const char *)bytes, size);

  return len > 0 && g_utf8_validate((const char *)bytes, len, NULL);
}

// Has the user named this routing source (or its stereo pair)?
static gboolean src_has_custom_name(struct routing_src *src) {
  if (is_src_linked(src))
    return elem_has_text(get_src_pair_name_elem(src));

  return elem_has_text(src->custom_name_elem);
}

// Has the user named this routing sink (or its stereo pair)?
static gboolean snk_has_custom_name(struct routing_snk *snk) {
  if (is_snk_linked(snk))
    return elem_has_text(get_snk_pair_name_elem(snk));

  return elem_has_text(snk->custom_name_elem);
}

// Get the routing source currently feeding a sink, or NULL if the
// sink is not connected (Off).
static struct routing_src *get_snk_routed_src(
  struct alsa_card   *card,
  struct routing_snk *snk
) {
  update_snk_effective_source(snk);

  int idx = snk->effective_source_idx;

  if (idx <= 0 || idx >= card->routing_srcs->len)
    return NULL;

  struct routing_src *src = &g_array_index(
    card->routing_srcs, struct routing_src, idx
  );

  return src->port_category == PC_OFF ? NULL : src;
}

static gint compare_snk_port_num(gconstpointer a, gconstpointer b) {
  const struct routing_snk *snk_a = *(const struct routing_snk **)a;
  const struct routing_snk *snk_b = *(const struct routing_snk **)b;

  return snk_a->elem->port_num - snk_b->elem->port_num;
}

static gint compare_src_port_num(gconstpointer a, gconstpointer b) {
  const struct routing_src *src_a = *(const struct routing_src **)a;
  const struct routing_src *src_b = *(const struct routing_src **)b;

  return src_a->port_num - src_b->port_num;
}

// Collect one name per PCM capture channel (the PCM routing sinks,
// i.e. what the computer records), in channel order. These map 1:1
// to the PipeWire capture channels.
//
// A channel is named after its own custom name if it has one,
// otherwise after the source routed to it.
static GArray *collect_pcm_capture_names(struct alsa_card *card) {
  GPtrArray *snks = g_ptr_array_new();

  for (int i = 0; i < card->routing_snks->len; i++) {
    struct routing_snk *snk = &g_array_index(
      card->routing_snks, struct routing_snk, i
    );
    if (snk->elem->port_category == PC_PCM)
      g_ptr_array_add(snks, snk);
  }

  g_ptr_array_sort(snks, compare_snk_port_num);

  GArray *names = g_array_new(FALSE, FALSE, sizeof(char *));

  for (guint i = 0; i < snks->len; i++) {
    struct routing_snk *snk = g_ptr_array_index(snks, i);
    char *name;

    if (snk_has_custom_name(snk)) {
      name = get_snk_export_name(snk);
    } else {
      struct routing_src *src = get_snk_routed_src(card, snk);
      name = src ? get_src_export_name(src) : g_strdup(UNUSED_NAME);
    }

    g_array_append_val(names, name);
  }

  g_ptr_array_free(snks, TRUE);

  return names;
}

// Join the export names of the sinks fed by a source, restricted to
// hardware sinks (hw_only) or to the other non-PCM sinks (mixer and
// DSP inputs). Returns NULL if there are none.
static char *join_fed_snk_names(
  struct alsa_card   *card,
  struct routing_src *src,
  gboolean            hw_only
) {
  GString *s = NULL;

  for (int i = 0; i < card->routing_snks->len; i++) {
    struct routing_snk *snk = &g_array_index(
      card->routing_snks, struct routing_snk, i
    );
    int category = snk->elem->port_category;

    if (hw_only ? category != PC_HW
                : (category == PC_HW || category == PC_PCM))
      continue;

    if (get_snk_routed_src(card, snk) != src)
      continue;

    char *name = get_snk_export_name(snk);

    if (!s)
      s = g_string_new(name);
    else
      g_string_append_printf(s, " + %s", name);

    g_free(name);
  }

  return s ? g_string_free(s, FALSE) : NULL;
}

// Collect one name per PCM playback channel (the PCM routing sources,
// i.e. what the computer plays), in channel order. These map 1:1 to
// the PipeWire playback channels.
//
// A channel is named after its own custom name if it has one,
// otherwise after the hardware outputs it feeds, otherwise after the
// mixer/DSP inputs it feeds.
static GArray *collect_pcm_playback_names(struct alsa_card *card) {
  GPtrArray *srcs = g_ptr_array_new();

  for (int i = 0; i < card->routing_srcs->len; i++) {
    struct routing_src *src = &g_array_index(
      card->routing_srcs, struct routing_src, i
    );
    if (src->port_category == PC_PCM)
      g_ptr_array_add(srcs, src);
  }

  g_ptr_array_sort(srcs, compare_src_port_num);

  GArray *names = g_array_new(FALSE, FALSE, sizeof(char *));

  for (guint i = 0; i < srcs->len; i++) {
    struct routing_src *src = g_ptr_array_index(srcs, i);
    char *name;

    if (src_has_custom_name(src)) {
      name = get_src_export_name(src);
    } else {
      name = join_fed_snk_names(card, src, TRUE);
      if (!name)
        name = join_fed_snk_names(card, src, FALSE);
      if (!name)
        name = g_strdup(UNUSED_NAME);
    }

    g_array_append_val(names, name);
  }

  g_ptr_array_free(srcs, TRUE);

  return names;
}

// Escape a name for use inside a double-quoted string of the
// WirePlumber (SPA JSON) config: backslash and double quote are
// escaped, control characters are replaced by a space.
// Returns newly allocated string.
static char *escape_name(const char *name) {
  GString *s = g_string_new(NULL);

  for (const char *c = name; *c; c++) {
    if (*c == '\\' || *c == '"')
      g_string_append_c(s, '\\');

    g_string_append_c(s, (unsigned char)*c < 0x20 ? ' ' : *c);
  }

  return g_string_free(s, FALSE);
}

// Format names array as a JSON-like WirePlumber array string with
// numeric prefix for Ardour sort order.
// prefix: "In" or "Out"
static char *format_channel_names(GArray *names, const char *prefix) {
  GString *s = g_string_new("[");

  for (guint i = 0; i < names->len; i++) {
    char *name = escape_name(g_array_index(names, char *, i));

    if (i > 0)
      g_string_append(s, ", ");

    g_string_append_printf(s, "\"%s %02d %s\"", prefix, i + 1, name);
    g_free(name);
  }

  g_string_append(s, "]");

  return g_string_free(s, FALSE);
}

// Free names array
static void free_names(GArray *names) {
  for (guint i = 0; i < names->len; i++)
    g_free(g_array_index(names, char *, i));
  g_array_free(names, TRUE);
}

// Build the WirePlumber config file content.
//
// The rules only match nodes exposing every PCM channel (the Direct
// and Pro Audio profiles), by channel count. A profile that
// splits the card into smaller nodes (UCM HiFi) must not match: each
// split node would take the first names of the list, whatever
// channels it carries.
static char *build_config(struct alsa_card *card) {
  GArray *in_names = collect_pcm_capture_names(card);
  GArray *out_names = collect_pcm_playback_names(card);

  char *in_str = format_channel_names(in_names, "In");
  char *out_str = format_channel_names(out_names, "Out");

  char *config = g_strdup_printf(
    "# Generated by alsa-scarlett-gui for device serial %s\n"
    "# Do not edit manually — regenerate with \"Export Names to PipeWire\"\n"
    "\n"
    "monitor.alsa.rules = [\n"
    "  {\n"
    "    matches = [\n"
    "      { node.name = \"~alsa_input.*%s.*\", audio.channels = %u }\n"
    "    ]\n"
    "    actions = {\n"
    "      update-props = {\n"
    "        node.channel-names = %s\n"
    "      }\n"
    "    }\n"
    "  }\n"
    "  {\n"
    "    matches = [\n"
    "      { node.name = \"~alsa_output.*%s.*\", audio.channels = %u }\n"
    "    ]\n"
    "    actions = {\n"
    "      update-props = {\n"
    "        node.channel-names = %s\n"
    "      }\n"
    "    }\n"
    "  }\n"
    "]\n",
    card->serial,
    card->serial, in_names->len, in_str,
    card->serial, out_names->len, out_str
  );

  g_free(in_str);
  g_free(out_str);
  free_names(in_names);
  free_names(out_names);

  return config;
}

// Check if WirePlumber is running
static gboolean is_wireplumber_running(void) {
  int status;
  gboolean ok = g_spawn_command_line_sync(
    "systemctl --user is-active wireplumber",
    NULL, NULL, &status, NULL
  );
  return ok && status == 0;
}

// Restart WirePlumber
static gboolean restart_wireplumber(void) {
  int status;
  gboolean ok = g_spawn_command_line_sync(
    "systemctl --user restart wireplumber",
    NULL, NULL, &status, NULL
  );
  return ok && status == 0;
}

int pipewire_export_names(struct alsa_card *card) {
  if (!card || !card->serial || !*card->serial)
    return -1;

  if (!card->routing_srcs || !card->routing_snks)
    return -1;

  // Build config directory path
  const char *config_home = g_get_user_config_dir();
  char *dir = g_build_filename(
    config_home, "wireplumber", "wireplumber.conf.d", NULL
  );

  // Create directory if needed
  if (g_mkdir_with_parents(dir, 0755) < 0) {
    g_warning("Failed to create directory: %s", dir);
    g_free(dir);
    return -1;
  }

  // Build file path
  char *filename = g_strdup_printf("90-focusrite-%s.conf", card->serial);
  char *path = g_build_filename(dir, filename, NULL);

  g_free(dir);
  g_free(filename);

  // Generate config content
  char *config = build_config(card);

  // Write file
  GError *error = NULL;
  if (!g_file_set_contents(path, config, -1, &error)) {
    g_warning("Failed to write %s: %s", path, error->message);
    g_error_free(error);
    g_free(config);
    g_free(path);
    return -1;
  }

  g_free(config);
  g_free(path);

  // Restart WirePlumber if running
  if (is_wireplumber_running()) {
    if (!restart_wireplumber()) {
      g_warning("Failed to restart WirePlumber");
      return -1;
    }
  }

  return 0;
}
