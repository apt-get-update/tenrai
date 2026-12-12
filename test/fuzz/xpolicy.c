/* SPDX-License-Identifier: MIT */
/* libFuzzer: module-sailfish's file-fed parsers, xpolicy.conf
 * (load_xpolicy_file) and the mainvolume steps (param_value, parse_steps).
 * Built and run by test/fuzz.sh. */
#include "module-sailfish.c"

int LLVMFuzzerTestOneInput (const uint8_t *d, size_t n);

int
LLVMFuzzerTestOneInput (const uint8_t *d, size_t n)
{
  static char path[512];
  WpSailfishPlugin s = { 0 };
  gchar *txt = g_strndup ((const gchar *) d, n);

  snprintf (path, sizeof path, "%s/x-%d.conf", g_getenv ("FZDIR"), getpid ());
  g_file_set_contents (path, (const gchar *) d, n, NULL);
  s.rules = g_ptr_array_new_with_free_func ((GDestroyNotify) rule_free);
  s.flags = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, g_free);
  s.vars = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, g_free);
  s.ports = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, g_free);
  s.profiles = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, g_free);
  load_xpolicy_file (&s, path);
  {
    gdouble gain[MAX_STEPS];
    g_autofree gchar *m = param_value (txt, "x-nemo.mainvolume.media");
    if (m)
      parse_steps (m, gain);
  }
  g_ptr_array_unref (s.rules);
  g_hash_table_unref (s.flags);
  g_hash_table_unref (s.vars);
  g_hash_table_unref (s.ports);
  g_hash_table_unref (s.profiles);
  g_free (txt);
  g_unlink (path);
  return 0;
}
