#include "catalog.h"
#include "pool.h"
#include <glib/gstdio.h>
#include <unistd.h>

static char *
write_fixture (const char *directory, const char *name)
{
  char *path = g_build_filename (directory, name, NULL);
  g_assert_true (g_file_set_contents (path, "image fixture", -1, NULL));
  return path;
}

int
main (void)
{
  g_autoptr(GPtrArray) files = NULL;
  g_autoptr(GError) error = NULL;
  g_autofree char *first = NULL, *second = NULL, *fifth = NULL, *selected = NULL, *overflow = NULL;
  g_autofree char *source_dir = g_build_filename (g_get_home_dir (), "imports", NULL);
  g_autofree char *a = NULL, *b = NULL, *c = NULL, *source = NULL, *same_name = NULL;
  g_autofree char *unrelated = NULL, *link = NULL;
  g_assert_nonnull (g_getenv ("PTYXIS_TEST_FIXTURE"));
  g_assert_cmpstr (g_getenv ("PTYXIS_TEST_FIXTURE"), ==, g_get_home_dir ());
  g_assert_cmpint (g_mkdir_with_parents (wallpaper_dir (), 0700), ==, 0);
  g_assert_cmpint (g_mkdir_with_parents (source_dir, 0700), ==, 0);
  a = write_fixture (wallpaper_dir (), "A.png");
  b = write_fixture (wallpaper_dir (), "B.JPG");
  c = write_fixture (wallpaper_dir (), "席拉.png");
  unrelated = write_fixture (wallpaper_dir (), "notes.txt");
  link = g_build_filename (wallpaper_dir (), "link.png", NULL);
  g_assert_cmpint (symlink (a, link), ==, 0);
  files = wallpaper_catalog ();
  g_assert_cmpuint (files->len, ==, 3);
  first = wallpaper_pool_pick (files, NULL, NULL);
  second = wallpaper_pool_pick (files, first, NULL);
  g_assert_nonnull (first);
  g_assert_cmpstr (first, !=, second);
  same_name = write_fixture (source_dir, "A.png");
  selected = wallpaper_move (same_name, 1, FALSE, &error);
  g_assert_no_error (error);
  g_assert_true (g_str_has_suffix (selected, "A (2).png"));
  g_assert_false (g_file_test (same_name, G_FILE_TEST_EXISTS));
  g_assert_true (g_file_test (a, G_FILE_TEST_EXISTS));
  g_clear_pointer (&source, g_free);
  source = write_fixture (source_dir, "Fifth.png");
  fifth = wallpaper_move (source, 5, FALSE, &error);
  g_assert_no_error (error);
  g_assert_nonnull (fifth);
  g_clear_pointer (&source, g_free);
  source = write_fixture (source_dir, "0-Overflow.png");
  g_assert_null (wallpaper_move (source, 5, FALSE, &error));
  g_assert_error (error, G_IO_ERROR, G_IO_ERROR_NO_SPACE);
  g_clear_error (&error);
  g_assert_true (g_file_test (source, G_FILE_TEST_EXISTS));
  overflow = wallpaper_move (source, 6, FALSE, &error);
  g_assert_no_error (error);
  g_assert_nonnull (overflow);
  g_assert_false (g_file_test (source, G_FILE_TEST_EXISTS));
  g_clear_pointer (&files, g_ptr_array_unref);
  files = wallpaper_catalog ();
  g_assert_cmpuint (files->len, ==, 6);
  g_assert_cmpstr (g_ptr_array_index (files, 5), ==, overflow);
  g_assert_false (wallpaper_can_select (FALSE, 5));
  g_assert_true (wallpaper_can_select (FALSE, 6));
  g_assert_true (wallpaper_can_select (TRUE, 1));
  g_assert_null (wallpaper_move (overflow, 5, FALSE, &error));
  g_assert_error (error, G_IO_ERROR, G_IO_ERROR_NO_SPACE);
  g_clear_error (&error);
  g_autofree char *applied = wallpaper_move (overflow, 1, TRUE, &error);
  g_assert_no_error (error);
  g_assert_cmpstr (applied, ==, overflow);

  gboolean sampled_overflow = FALSE;
  g_random_set_seed (73);
  for (unsigned i = 0; i < 12; i++)
    {
      g_autoptr(GPtrArray) sample = wallpaper_pool_sample (files);
      sampled_overflow |= wallpaper_pool_contains (sample, overflow);
    }
  g_assert_true (sampled_overflow);
  g_autoptr(GPtrArray) pool = wallpaper_pool_sample (files);
  g_assert_cmpuint (pool->len, ==, 5);
  const char *outside = NULL;
  for (guint i = 0; i < files->len; i++)
    if (!wallpaper_pool_contains (pool, files->pdata[i]))
      {
        g_assert_null (outside);
        outside = files->pdata[i];
      }
  g_assert_nonnull (outside);
  g_assert_false (wallpaper_pool_change (pool, PWALL_POOL_ADD, outside, NULL, &error));
  g_assert_error (error, G_IO_ERROR, G_IO_ERROR_NO_SPACE);
  g_clear_error (&error);
  g_autofree char *old = g_strdup (pool->pdata[0]);
  g_assert_false (wallpaper_pool_change (pool, PWALL_POOL_REPLACE, old, pool->pdata[1], &error));
  g_assert_error (error, G_IO_ERROR, G_IO_ERROR_EXISTS);
  g_clear_error (&error);
  g_assert_cmpstr (pool->pdata[0], ==, old);
  g_assert_true (wallpaper_pool_change (pool, PWALL_POOL_REPLACE, old, outside, &error));
  g_assert_cmpstr (pool->pdata[0], ==, outside);
  g_assert_false (wallpaper_pool_contains (pool, old));
  g_assert_true (wallpaper_pool_change (pool, PWALL_POOL_REMOVE, outside, NULL, &error));
  g_assert_false (wallpaper_pool_contains (pool, outside));
  g_assert_true (wallpaper_pool_change (pool, PWALL_POOL_ADD, old, NULL, &error));
  g_assert_true (wallpaper_pool_contains (pool, old));
  g_assert_true (g_file_test (outside, G_FILE_TEST_IS_REGULAR));
  g_assert_no_error (error);

  g_autoptr(GHashTable) tried = g_hash_table_new (g_str_hash, g_str_equal);
  for (guint i = 1; i < pool->len; i++)
    g_hash_table_add (tried, pool->pdata[i]);
  g_autofree char *only = wallpaper_pool_pick (pool, pool->pdata[0], tried);
  g_assert_cmpstr (only, ==, pool->pdata[0]);
  g_hash_table_add (tried, pool->pdata[0]);
  g_assert_null (wallpaper_pool_pick (pool, NULL, tried));
  g_ptr_array_set_size (pool, 0);
  g_assert_null (wallpaper_pool_pick (pool, NULL, NULL));
  g_print ("PASS: move, collision, import limits, pool cap, add, remove, replace, fallback and empty pool\n");
  return 0;
}
