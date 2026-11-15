// SPDX-FileCopyrightText: 2026 Geoffrey D. Bennett <g@b4.vu>
// SPDX-License-Identifier: GPL-3.0-or-later

#include <assert.h>
#include <glib.h>
#include <glib/gstdio.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "optional-state.h"

static void pump_main_loop_ms(int ms) {
  GMainLoop *loop = g_main_loop_new(NULL, FALSE);
  g_timeout_add(ms, (GSourceFunc)g_main_loop_quit, loop);
  g_main_loop_run(loop);
  g_main_loop_unref(loop);
}

int main(void) {
  char *tmpdir = g_dir_make_tmp("scarlett-opt-state-XXXXXX", NULL);
  assert(tmpdir != NULL);
  assert(g_setenv("XDG_CONFIG_HOME", tmpdir, TRUE));

  umask(0022);

  struct alsa_card card = {
    .serial = "TEST0001",
    .name = "Scarlett Test 2i2"
  };

  assert(optional_state_save(
    &card, CONFIG_SECTION_DEVICE, "remote_server_sk", "deadbeef"
  ) == 0);

  // Allow 100 ms debounce timer to flush to disk
  pump_main_loop_ms(250);

  char *conf_dir = g_build_filename(tmpdir, "alsa-scarlett-gui", NULL);
  char *conf_path = g_build_filename(conf_dir, "TEST0001.conf", NULL);

  struct stat st_dir;
  assert(stat(conf_dir, &st_dir) == 0);
  if ((st_dir.st_mode & 0777) != 0700) {
    fprintf(stderr, "FAIL: config dir mode is %04o, expected 0700\n",
            st_dir.st_mode & 0777);
    return 1;
  }

  struct stat st_file;
  assert(stat(conf_path, &st_file) == 0);
  if ((st_file.st_mode & 0777) != 0600) {
    fprintf(stderr, "FAIL: state file mode is %04o, expected 0600\n",
            st_file.st_mode & 0777);
    return 1;
  }

  // Legacy 0644 file / 0755 dir must also be tightened on load
  assert(chmod(conf_dir, 0755) == 0);
  assert(chmod(conf_path, 0644) == 0);
  GHashTable *loaded = optional_state_load(&card, CONFIG_SECTION_DEVICE);
  assert(loaded != NULL);
  assert(strcmp(g_hash_table_lookup(loaded, "remote_server_sk"), "deadbeef") == 0);
  g_hash_table_destroy(loaded);

  assert(stat(conf_dir, &st_dir) == 0);
  assert(stat(conf_path, &st_file) == 0);
  if ((st_dir.st_mode & 0777) != 0700 || (st_file.st_mode & 0777) != 0600) {
    fprintf(stderr, "FAIL: permissions not tightened on load (%04o / %04o)\n",
            st_dir.st_mode & 0777, st_file.st_mode & 0777);
    return 1;
  }

  g_unlink(conf_path);
  g_rmdir(conf_dir);
  g_rmdir(tmpdir);
  g_free(conf_path);
  g_free(conf_dir);
  g_free(tmpdir);

  printf("All optional-state security tests passed!\n");
  return 0;
}
