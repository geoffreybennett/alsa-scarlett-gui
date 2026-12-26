// SPDX-FileCopyrightText: 2022-2025 Geoffrey D. Bennett <g@b4.vu>
// SPDX-License-Identifier: GPL-3.0-or-later

#include "gtkdial.h"
#include "stringhelper.h"
#include "widget-gain.h"
#include "db.h"

// level meter colours for gain dials with level display
static const int level_breakpoints[] = { -80, -18, -12, -6, -3, -1 };
static const double level_colours[] = {
  0.00, 1.00, 0.00, // -80
  0.75, 1.00, 0.00, // -18
  1.00, 1.00, 0.00, // -12
  1.00, 0.75, 0.00, //  -6
  1.00, 0.50, 0.00, //  -3
  1.00, 0.00, 0.00  //  -1
};

struct gain {
  struct alsa_elem *elem;
  struct alsa_elem *direct_monitor_elem;
  GtkWidget        *vbox;
  GtkWidget        *dial;
  GtkWidget        *label;
  int               zero_is_off;
  float             scale;

  // Stereo support: additional elements controlled in sync
  struct alsa_elem *elems[MAX_STEREO_GAIN_ELEMS];
  int               elem_count;
  int               syncing;  // flag to prevent infinite callback loops

  // Monitor Mix controls corresponding to each of elems[]
  struct alsa_elem *monitor_mix_elem[MAX_STEREO_GAIN_ELEMS][2];
};

// Set one of the controlled elements, and its corresponding Direct
// Monitor Mix control if there is one and Direct Monitor is enabled
static void set_gain_elem(struct gain *data, int i, int value) {
  alsa_set_elem_value(data->elems[i], value);

  // Direct Monitor control?
  if (!data->direct_monitor_elem)
    return;

  // Direct Monitor enabled?
  int direct_monitor = alsa_get_elem_value(data->direct_monitor_elem);

  if (!direct_monitor)
    return;

  // Get the corresponding Mix control
  struct alsa_elem *monitor_mix =
    data->monitor_mix_elem[i][direct_monitor - 1];
  if (!monitor_mix)
    return;

  // Update it
  alsa_set_elem_value(monitor_mix, value);
}

static void gain_changed(GtkWidget *widget, struct gain *data) {
  int value = gtk_dial_get_value(GTK_DIAL(data->dial));

  // Stereo widget: set all controlled elements
  if (data->elem_count > 1) {
    data->syncing = 1;
    for (int i = 0; i < data->elem_count; i++)
      set_gain_elem(data, i, value);
    data->syncing = 0;
    return;
  }

  // Single element widget
  set_gain_elem(data, 0, value);
}

static void gain_updated(
  struct alsa_elem *elem,
  void             *private
) {
  struct gain *data = private;

  // Skip if we're syncing (to prevent infinite callback loops)
  if (data->syncing)
    return;

  int is_writable = alsa_get_elem_writable(elem);
  gtk_widget_set_sensitive(data->dial, is_writable);

  int alsa_value = alsa_get_elem_value(elem);

  // Stereo widget: sync all other elements to match this one
  if (data->elem_count > 1) {
    data->syncing = 1;
    for (int i = 0; i < data->elem_count; i++) {
      if (data->elems[i] != elem) {
        int other_val = alsa_get_elem_value(data->elems[i]);
        if (other_val != alsa_value)
          alsa_set_elem_value(data->elems[i], alsa_value);
      }
    }
    data->syncing = 0;
  }

  gtk_dial_set_value(GTK_DIAL(data->dial), alsa_value);

  char s[20];
  char *p = s;
  float value;
  int min_db = round(elem->min_cdB / 100.0);
  int max_db = round(elem->max_cdB / 100.0);

  if (elem->dB_type == SND_CTL_TLVT_DB_LINEAR) {
    value = linear_value_to_db(
      alsa_value,
      elem->min_val,
      elem->max_val,
      min_db,
      max_db
    );
  } else {
    value = ((float)(alsa_value - elem->min_val)) * data->scale + (elem->min_cdB / 100.0);
    if (value > max_db)
      value = max_db;
    else if (value < min_db)
      value = min_db;
  }

  if (data->zero_is_off && value == min_db) {
    p += sprintf(p, "−∞");
  } else {
    if (data->scale <= 0.5)
      value = round(value * 10) / 10;
    if (value < 0)
      p += sprintf(p, "−");
    else if (value > 0)
      p += sprintf(p, "+");
    if (data->scale <= 0.5)
      p += snprintf(p, 10, "%.1f", fabs(value));
    else
      p += snprintf(p, 10, "%.0f", fabs(value));
  }
  if (data->scale > 0.5)
    p += sprintf(p, "dB");

  gtk_label_set_text(GTK_LABEL(data->label), s);
}

// 4th Gen Solo and 2i2 have Mix & Direct Monitor controls which
// interact. If direct monitor is enabled and the Mix A/B controls are
// changed, then the Monitor Mix Playback Volume controls are changed
// too so that the mix settings are restored when direct monitor is
// later enabled again.
static void find_direct_monitor_controls(struct gain *data, int elem_num) {
  struct alsa_elem *elem = data->elems[elem_num];
  GPtrArray *elems = elem->card->elems;

  // Card has no direct monitor control?
  struct alsa_elem *direct_monitor_elem = get_elem_by_prefix(
    elems,
    "Direct Monitor Playback"
  );
  if (!direct_monitor_elem)
    return;

  // Card has no mixer?
  if (strncmp(elem->name, "Mix ", 4) != 0 ||
      !strstr(elem->name, "Playback Volume"))
    return;

  char mix_letter = elem->name[4];
  int input_num = get_num_from_string(elem->name);

  // Find the Monitor Mix control for the 4th Gen Solo
  if (strstr(direct_monitor_elem->name, "Switch")) {
    char s[80];
    sprintf(
      s,
      "Monitor Mix %c Input %02d Playback Volume",
      mix_letter, input_num
    );

    struct alsa_elem *monitor_mix_elem = get_elem_by_name(elems, s);
    if (!monitor_mix_elem)
      return;

    data->direct_monitor_elem = direct_monitor_elem;
    data->monitor_mix_elem[elem_num][0] = monitor_mix_elem;

  // Find the Monitor Mix controls for the 4th Gen 2i2
  } else if (strstr(direct_monitor_elem->name, "Enum")) {
    for (int i = 0; i <= 1; i++) {
      char s[80];
      sprintf(
        s,
        "Monitor %d Mix %c Input %02d Playback Volume",
        i + 1, mix_letter, input_num
      );

      struct alsa_elem *monitor_mix_elem = get_elem_by_name(elems, s);
      if (!monitor_mix_elem)
        return;

      data->direct_monitor_elem = direct_monitor_elem;
      data->monitor_mix_elem[elem_num][i] = monitor_mix_elem;
    }

  } else {
    fprintf(stderr, "Couldn't find direct monitor mix control\n");
  }
}

// Shared initialisation for gain widgets: creates vbox, dial, label,
// configures taper and level display from the primary element.
static void init_gain_widget(
  struct gain      *data,
  struct alsa_elem *elem,
  int               zero_is_off,
  int               widget_taper,
  int               can_control,
  gboolean          show_level
) {
  data->elem = elem;
  data->vbox = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
  gtk_widget_set_hexpand(data->vbox, TRUE);
  gtk_widget_set_valign(data->vbox, GTK_ALIGN_START);
  gtk_widget_set_vexpand(data->vbox, TRUE);

  gboolean is_linear = elem->dB_type == SND_CTL_TLVT_DB_LINEAR;
  double step;

  if (is_linear) {
    data->scale = 0.5;
    step = 0.5;
  } else {
    data->scale = (float)(elem->max_cdB - elem->min_cdB) / 100.0 /
                         (elem->max_val - elem->min_val);
    step = 1;
  }
  data->dial = gtk_dial_new_with_range(
    elem->min_val, elem->max_val, step, 3 / data->scale
  );

  int zero_db_value;
  if (is_linear) {
    zero_db_value = cdb_to_linear_value(
      0, elem->min_val, elem->max_val, elem->min_cdB, elem->max_cdB
    );
  } else {
    zero_db_value = (int)(
      (0 - elem->min_cdB) / 100.0 / data->scale + elem->min_val
    );
  }

  gtk_dial_set_zero_db(GTK_DIAL(data->dial), zero_db_value);
  gtk_dial_set_is_linear(GTK_DIAL(data->dial), is_linear);

  int gtk_dial_taper;
  if (widget_taper == WIDGET_GAIN_TAPER_LINEAR)
    gtk_dial_taper = GTK_DIAL_TAPER_LINEAR;
  else if (widget_taper == WIDGET_GAIN_TAPER_LOG)
    gtk_dial_taper = GTK_DIAL_TAPER_LOG;
  else
    gtk_dial_taper = GTK_DIAL_TAPER_LINEAR;
  gtk_dial_set_taper(GTK_DIAL(data->dial), gtk_dial_taper);

  if (widget_taper == WIDGET_GAIN_TAPER_GEN4_VOLUME)
    gtk_dial_set_taper_linear_breakpoints(
      GTK_DIAL(data->dial),
      (const double[]){ 0.488, 0.76 },
      (const double[]){ 0.07, 0.4 },
      2
    );

  gtk_dial_set_can_control(GTK_DIAL(data->dial), can_control);

  if (show_level) {
    gtk_dial_set_show_level(GTK_DIAL(data->dial), TRUE);
    gtk_dial_set_peak_hold(GTK_DIAL(data->dial), 1000);
    gtk_dial_set_level_meter_colours(
      GTK_DIAL(data->dial),
      level_breakpoints,
      level_colours,
      sizeof(level_breakpoints) / sizeof(int)
    );
    gtk_dial_set_off_db(GTK_DIAL(data->dial), -45);
  }

  data->label = gtk_label_new(NULL);
  gtk_widget_add_css_class(data->label, "gain");
  gtk_widget_set_vexpand(data->dial, TRUE);
  data->zero_is_off = zero_is_off;
}

// Finish gain widget assembly: connect signal, trigger initial
// update, pack widgets, store object data pointers.
static GtkWidget *finish_gain_widget(struct gain *data) {
  g_signal_connect(
    data->dial, "value-changed", G_CALLBACK(gain_changed), data
  );

  for (int i = 0; i < data->elem_count; i++)
    alsa_elem_add_callback(data->elems[i], gain_updated, data, NULL);

  gain_updated(data->elem, data);

  gtk_box_append(GTK_BOX(data->vbox), data->dial);
  gtk_box_append(GTK_BOX(data->vbox), data->label);

  g_object_set_data(G_OBJECT(data->vbox), "dial", data->dial);
  g_object_set_data(G_OBJECT(data->vbox), "gain_data", data);

  return data->vbox;
}

GtkWidget *make_gain_alsa_elem(
  struct alsa_elem *elem,
  int               zero_is_off,
  int               widget_taper,
  int               can_control,
  gboolean          show_level
) {
  struct gain *data = calloc(1, sizeof(struct gain));
  data->elem_count = 1;
  data->elems[0] = elem;

  init_gain_widget(data, elem, zero_is_off, widget_taper,
                   can_control, show_level);
  find_direct_monitor_controls(data, 0);

  return finish_gain_widget(data);
}

GtkWidget *get_gain_dial(GtkWidget *gain_widget) {
  return g_object_get_data(G_OBJECT(gain_widget), "dial");
}

void cleanup_gain_widget(GtkWidget *gain_widget) {
  if (!gain_widget)
    return;

  struct gain *data = g_object_get_data(
    G_OBJECT(gain_widget), "gain_data"
  );
  if (!data)
    return;

  for (int i = 0; i < data->elem_count; i++) {
    if (data->elems[i])
      alsa_elem_remove_callbacks_by_data(data->elems[i], data);
  }

  g_object_set_data(G_OBJECT(gain_widget), "gain_data", NULL);
  free(data);
}

GtkWidget *make_stereo_gain_alsa_elem(
  struct alsa_elem **elems,
  int               elem_count,
  int               zero_is_off,
  int               widget_taper,
  int               can_control,
  gboolean          show_level
) {
  if (elem_count < 1 || elem_count > MAX_STEREO_GAIN_ELEMS)
    return NULL;

  struct gain *data = calloc(1, sizeof(struct gain));
  data->elem_count = elem_count;
  for (int i = 0; i < elem_count; i++)
    data->elems[i] = elems[i];

  init_gain_widget(data, elems[0], zero_is_off, widget_taper,
                   can_control, show_level);
  for (int i = 0; i < elem_count; i++)
    find_direct_monitor_controls(data, i);

  return finish_gain_widget(data);
}
