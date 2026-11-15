// SPDX-FileCopyrightText: 2022-2026 Geoffrey D. Bennett <g@b4.vu>
// SPDX-License-Identifier: GPL-3.0-or-later

#include <gtk/gtk.h>
#include <string.h>

#include "config-display.h"
#include "firmware-store.h"
#include "iface-mixer.h"
#include "iface-no-mixer.h"
#include "iface-none.h"
#include "iface-unknown.h"
#include "iface-update.h"
#include "iface-waiting.h"
#include "main.h"
#include "menu.h"
#include "online-check.h"
#include "routing-lines.h"
#include "scarlett4-firmware.h"
#include "update-notice.h"
#include "window-autogain.h"
#include "window-iface.h"
#include "window-mixer.h"
#include "window-routing.h"
#include "window-startup.h"
#include "optional-controls.h"
#include "remote-server.h"

static GtkWidget *no_cards_window;
static int window_count;

// Get the window title for a card
// Uses the Name element if available, otherwise card->name
// Returns newly allocated string that must be freed
char *get_card_window_title(struct alsa_card *card) {
  struct alsa_elem *name_elem = optional_controls_get_name_elem(card);

  if (name_elem) {
    size_t size;
    const void *bytes = alsa_get_elem_bytes(name_elem, &size);

    if (bytes && size > 0) {
      // find actual string length (up to first null byte)
      size_t str_len = strnlen((const char *)bytes, size);

      // only use if non-empty and valid UTF-8
      if (str_len > 0 && g_utf8_validate((const char *)bytes, str_len, NULL)) {
        char *custom_name = g_strndup((const char *)bytes, str_len);
        char *title = g_strdup_printf("%s - %s", card->name, custom_name);
        g_free(custom_name);
        return title;
      }
    }
  }

  // no custom name or it's empty, use serial number if available
  if (card->serial && *card->serial)
    return g_strdup_printf("%s - %s", card->name, card->serial);

  // no serial number either, just use card name
  return g_strdup(card->name);
}

// Update all window titles when the name changes
static void update_window_titles(struct alsa_elem *elem, void *private) {
  struct alsa_card *card = private;

  char *title = get_card_window_title(card);

  // update main window
  if (card->window_main)
    gtk_window_set_title(GTK_WINDOW(card->window_main), title);

  // update sub-windows with appropriate suffixes
  if (card->window_routing) {
    char *routing_title = g_strdup_printf("%s - Routing", title);
    gtk_window_set_title(GTK_WINDOW(card->window_routing), routing_title);
    g_free(routing_title);
  }

  if (card->window_mixer) {
    char *mixer_title = g_strdup_printf("%s - Mixer", title);
    gtk_window_set_title(GTK_WINDOW(card->window_mixer), mixer_title);
    g_free(mixer_title);
  }

  if (card->window_levels) {
    char *levels_title = g_strdup_printf("%s - Levels", title);
    gtk_window_set_title(GTK_WINDOW(card->window_levels), levels_title);
    g_free(levels_title);
  }

  if (card->window_configuration) {
    char *config_title = g_strdup_printf("%s - Configuration", title);
    gtk_window_set_title(GTK_WINDOW(card->window_configuration), config_title);
    g_free(config_title);
  }

  if (card->window_dsp) {
    char *dsp_title = g_strdup_printf("%s - DSP", title);
    gtk_window_set_title(GTK_WINDOW(card->window_dsp), dsp_title);
    g_free(dsp_title);
  }

  if (card->window_autogain) {
    char *autogain_title = g_strdup_printf("%s - Autogain", title);
    gtk_window_set_title(GTK_WINDOW(card->window_autogain), autogain_title);
    g_free(autogain_title);
  }

  g_free(title);
}

// Clean up gain widget lists
static void cleanup_gain_widget_lists(struct alsa_card *card) {
  cleanup_input_gain_widgets(card);
  cleanup_output_gain_widgets(card);
  cleanup_mixer_gain_widgets(card);

  for (GList *l = card->dsp_comp_widgets; l != NULL; l = l->next)
    g_free(l->data);
  g_list_free(card->dsp_comp_widgets);
  card->dsp_comp_widgets = NULL;
}

// Clean up subwindows
static void cleanup_subwindows(struct alsa_card *card) {
  // Release refs on routing widgets before destroying routing window
  cleanup_routing_widgets(card);

  if (card->window_routing) {
    gtk_window_destroy(GTK_WINDOW(card->window_routing));
    card->window_routing = NULL;
  }
  if (card->window_mixer) {
    gtk_window_destroy(GTK_WINDOW(card->window_mixer));
    card->window_mixer = NULL;
  }
  if (card->window_levels) {
    gtk_window_destroy(GTK_WINDOW(card->window_levels));
    card->window_levels = NULL;
  }
  if (card->window_configuration) {
    gtk_window_destroy(GTK_WINDOW(card->window_configuration));
    card->window_configuration = NULL;
  }
  if (card->window_modal) {
    gtk_window_destroy(GTK_WINDOW(card->window_modal));
    card->window_modal = NULL;
  }
  if (card->window_dsp) {
    gtk_window_destroy(GTK_WINDOW(card->window_dsp));
    card->window_dsp = NULL;
  }

  destroy_autogain_window(card);
}

// Release everything hanging off the main window. The caller must
// destroy the window itself afterwards.
static void teardown_main_window_state(struct alsa_card *card) {

  // set to NULL first so timer callbacks can detect cleanup is happening
  card->window_main = NULL;

  // cancel the levels timer before destroying windows
  if (card->levels_timer) {
    g_source_remove(card->levels_timer);
    card->levels_timer = 0;
  }

  if (card->remote_server)
    remote_server_stop(card->remote_server);

  routing_levels_cleanup(card);
  cleanup_gain_widget_lists(card);
  cleanup_subwindows(card);
}

// Handle main window close - clean up before window is destroyed
static gboolean main_window_close_request(GtkWindow *w, gpointer data) {
  struct alsa_card *card = data;

  teardown_main_window_state(card);

  return FALSE;
}

static void create_card_window(struct alsa_card *card) {
  if (no_cards_window) {
    gtk_window_destroy(GTK_WINDOW(no_cards_window));
    no_cards_window = NULL;
  }

  // This function only ever creates a window; a caller replacing one
  // must close it first with close_card_window()
  window_count++;

  int has_configuration = true;
  int has_mixer = true;
  int is_update_iface = false;

  // Check if the FCP driver is not initialised yet
  if (card->driver_type == DRIVER_TYPE_SOCKET_UNINIT) {
    card->window_main_contents = create_iface_waiting_main(card);
    has_configuration = false;
    has_mixer = false;

    // Create minimal window with only the waiting interface
    card->window_main = gtk_application_window_new(app);
    gtk_window_set_resizable(GTK_WINDOW(card->window_main), FALSE);

    char *title = get_card_window_title(card);
    gtk_window_set_title(GTK_WINDOW(card->window_main), title);
    g_free(title);

    g_signal_connect(
      card->window_main, "close-request",
      G_CALLBACK(main_window_close_request), card
    );

    gtk_window_set_child(GTK_WINDOW(card->window_main), card->window_main_contents);
    gtk_widget_set_visible(card->window_main, TRUE);

    return;
  }

  struct alsa_elem *msd_elem =
    get_elem_by_name(card->elems, "MSD Mode Switch");
  int in_msd_mode = msd_elem && alsa_get_elem_value(msd_elem);

  struct alsa_elem *firmware_elem =
    get_elem_by_name(card->elems, "Firmware Version");
  struct alsa_elem *min_firmware_elem =
    get_elem_by_name(card->elems, "Minimum Firmware Version");
  int firmware_version = 0;
  int min_firmware_version = 0;
  if (firmware_elem && min_firmware_elem) {
    firmware_version = alsa_get_elem_value(firmware_elem);
    min_firmware_version = alsa_get_elem_value(min_firmware_elem);
  }

  int update_available = card_firmware_update_available(card);

  /* A device part-way through an upgrade is running the leapfrog
   * firmware, an intermediate version that is not below the minimum, so
   * only this says it has an upgrade to finish.
   */
  int mid_upgrade = card->driver_type == DRIVER_TYPE_SOCKET &&
                    scarlett4_is_mid_upgrade(card);

  // set has_levels flag and load display prefs before building UI
  card->has_levels =
    !!get_elem_by_name(card->elems, "Level Meter");
  load_display_prefs(card);

  /* Take over the window for a firmware update when it is required, when
   * an upgrade is part-way through and needs finishing, or when one is
   * available and the device is being rebooted anyway, since updating
   * clears MSD mode. A working device is otherwise left alone whatever
   * its driver, the update notice offering the update without insisting
   * on it — and taking over here is what makes that notice redundant, so
   * it is left off.
   */
  if (firmware_version < min_firmware_version || mid_upgrade ||
      (update_available && in_msd_mode)) {
    card->window_main_contents =
      create_iface_update_main(card, mid_upgrade);
    has_configuration = false;
    has_mixer = false;
    is_update_iface = true;

  // Scarlett Gen 1
  } else if (get_elem_by_prefix(card->elems, "Matrix")) {
    card->window_main_contents = create_iface_mixer_main(card);

  // Scarlett Gen 2, Gen 3 4i4+, Gen 4, Clarett, or Vocaster
  } else if (get_elem_by_prefix(card->elems, "Mixer")) {
    card->window_main_contents = create_iface_mixer_main(card);

  // Scarlett Gen 3 Solo or 2i2
  } else if (get_elem_by_prefix(card->elems, "Phantom")) {
    card->window_main_contents = create_iface_no_mixer_main(card);
    has_mixer = false;

  // Scarlett Gen 3+ or Vocaster in MSD Mode
  } else if (msd_elem) {
    card->window_main_contents = create_startup_controls(card);
    has_configuration = false;
    has_mixer = false;

  // Unknown
  } else {
    card->window_main_contents = create_iface_unknown_main();
    has_configuration = false;
    has_mixer = false;
  }

  card->window_main = gtk_application_window_new(app);
  gtk_window_set_resizable(GTK_WINDOW(card->window_main), FALSE);

  char *title = get_card_window_title(card);
  gtk_window_set_title(GTK_WINDOW(card->window_main), title);
  g_free(title);

  g_signal_connect(
    card->window_main, "close-request",
    G_CALLBACK(main_window_close_request), card
  );

  gtk_application_window_set_show_menubar(
    GTK_APPLICATION_WINDOW(card->window_main), TRUE
  );
  add_window_action_map(GTK_WINDOW(card->window_main));
  add_screenshot_action_map(card);
  if (has_configuration)
    add_configuration_action_map(card);
  if (has_mixer)
    add_mixer_action_map(card);
  if (card->window_dsp)
    add_dsp_action_map(card);
  if (card->device)
    add_load_save_action_map(card);

  restore_window_visibility(card);

  // overlay so that pop-up controls (e.g. level dials) can float in
  // the main window surface, where drags keep tracking outside the
  // pop-up (a GtkPopover is a separate surface and its drag gestures
  // are cancelled when the pointer leaves it)
  GtkWidget *overlay = gtk_overlay_new();
  gtk_overlay_set_child(GTK_OVERLAY(overlay), card->window_main_contents);

  /* The notice sits above the interface, except on the update interface,
   * which already says an update is available and carries its own button.
   */
  GtkWidget *notice =
    is_update_iface ? NULL : create_update_notice(card);

  if (notice) {

    /* The box carries the window background, since the interface's own
     * frame paints only behind itself.
     */
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);

    gtk_widget_add_css_class(box, "window-frame");
    gtk_widget_add_css_class(box, "notice-holder");

    gtk_box_append(GTK_BOX(box), notice);
    gtk_box_append(GTK_BOX(box), overlay);
    gtk_window_set_child(GTK_WINDOW(card->window_main), box);
  } else {
    gtk_window_set_child(GTK_WINDOW(card->window_main), overlay);
  }

  // register callback to update window titles when name changes
  struct alsa_elem *name_elem = optional_controls_get_name_elem(card);
  if (name_elem)
    alsa_elem_add_callback(name_elem, update_window_titles, card, NULL);

  gtk_widget_set_visible(card->window_main, TRUE);
}

void create_no_card_window(void) {
  if (!window_count)
    no_cards_window = create_window_iface_none(app);
}

// Close a card's main window and everything hanging off it
static void close_card_window(struct alsa_card *card) {
  GtkWidget *old_window = card->window_main;

  teardown_main_window_state(card);
  if (old_window)
    gtk_window_destroy(GTK_WINDOW(old_window));

  // paired with the increment in create_card_window(); the close-request
  // path leaves the count to card removal
  window_count--;
}

static void destroy_card_window(struct alsa_card *card) {
  close_card_window(card);

  // if last window, display the "no card found" blank window
  create_no_card_window();
}

/* alsa.c reports card lifecycle events; presenting them is this file's
 * business.
 *
 * The update status is computed before the window that shows it is
 * built, and discarded after the window that showed it is gone.
 */
static void card_lifecycle_ready(struct alsa_card *card) {
#ifdef HAVE_ONLINE_UPDATE
  online_check_card_ready(card);
#endif
  create_card_window(card);
}

static void card_lifecycle_closing(struct alsa_card *card, int gone) {
  if (gone) {
    destroy_card_window(card);
#ifdef HAVE_ONLINE_UPDATE
    online_check_card_gone(card);
#endif
  } else {
    close_card_window(card);
  }
}

void window_iface_init(void) {
  static const struct alsa_card_lifecycle lifecycle = {
    .ready = card_lifecycle_ready,
    .closing = card_lifecycle_closing
  };

  alsa_set_card_lifecycle(&lifecycle);
}

void check_modal_window_closed(void) {
  if (!window_count)
    gtk_widget_set_visible(no_cards_window, TRUE);
}
