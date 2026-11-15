// SPDX-FileCopyrightText: 2026 Geoffrey D. Bennett <g@b4.vu>
// SPDX-License-Identifier: GPL-3.0-or-later

#include <assert.h>
#include <math.h>
#include <stdio.h>

#include "glow.h"

int main(void) {
  double levels[2] = { -12.5, -3.0 };
  struct alsa_card card = {
    .routing_levels = levels,
    .routing_levels_count = 2
  };
  struct alsa_card empty_card = {
    .routing_levels = NULL,
    .routing_levels_count = 0
  };
  struct routing_src src_neg = { .level_index = -1, .port_category = PC_HW };
  struct routing_src src_oob = { .level_index = 5, .port_category = PC_HW };
  struct routing_src src_ok  = { .level_index = 1, .port_category = PC_HW };
  struct routing_snk snk_oob = { .level_index = 5 };
  struct routing_snk snk_ok  = { .level_index = 0 };
  int known = -1;

  assert(fabs(get_routing_src_level_db(NULL, &src_ok) - LEVEL_DB_MIN) < 1e-6);
  assert(fabs(get_routing_src_level_db(&card, NULL) - LEVEL_DB_MIN) < 1e-6);
  assert(fabs(get_routing_src_level_db(&empty_card, &src_ok) - LEVEL_DB_MIN) < 1e-6);
  assert(fabs(get_routing_src_level_db(&card, &src_neg) - LEVEL_DB_MIN) < 1e-6);
  assert(fabs(get_routing_src_level_db(&card, &src_oob) - LEVEL_DB_MIN) < 1e-6);
  assert(fabs(get_routing_src_level_db(&card, &src_ok) - (-3.0)) < 1e-6);

  assert(fabs(get_routing_src_level(NULL, &src_ok, &known) - LEVEL_DB_MIN) < 1e-6);
  assert(known == 0);
  assert(fabs(get_routing_src_level(&card, &src_oob, &known) - LEVEL_DB_MIN) < 1e-6);
  assert(known == 0);
  assert(fabs(get_routing_src_level(&card, &src_neg, &known) - LEVEL_DB_MIN) < 1e-6);
  assert(known == 0);
  assert(fabs(get_routing_src_level(&card, &src_ok, &known) - (-3.0)) < 1e-6);
  assert(known == 1);

  assert(fabs(get_routing_snk_level(NULL, &snk_ok, &known) - LEVEL_DB_MIN) < 1e-6);
  assert(known == 0);
  assert(fabs(get_routing_snk_level(&card, NULL, &known) - LEVEL_DB_MIN) < 1e-6);
  assert(known == 0);
  assert(fabs(get_routing_snk_level(&card, &snk_oob, &known) - LEVEL_DB_MIN) < 1e-6);
  assert(known == 0);
  assert(fabs(get_routing_snk_level(&card, &snk_ok, &known) - (-12.5)) < 1e-6);
  assert(known == 1);

  assert(get_routing_snk_level_index(NULL) == -1);
  assert(get_routing_snk_level_index(&snk_ok) == 0);

  printf("All glow bounds tests passed!\n");
  return 0;
}
