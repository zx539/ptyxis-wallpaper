#include "catalog.h"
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
  first = wallpaper_pick (files, NULL);
  second = wallpaper_pick (files, first);
  g_assert_nonnull (first);
  g_assert_cmpstr (first, !=, second);
  same_name = write_fixture (source_dir, "A.png");
  selected = wallpaper_move (same_name, 1, &error);
  g_assert_no_error (error);
  g_assert_true (g_str_has_suffix (selected, "A (2).png"));
  g_assert_false (g_file_test (same_name, G_FILE_TEST_EXISTS));
  g_assert_true (g_file_test (a, G_FILE_TEST_EXISTS));
  g_clear_pointer (&source, g_free);
  source = write_fixture (source_dir, "Fifth.png");
  fifth = wallpaper_move (source, 5, &error);
  g_assert_no_error (error);
  g_assert_nonnull (fifth);
  g_clear_pointer (&source, g_free);
  source = write_fixture (source_dir, "0-Overflow.png");
  g_assert_null (wallpaper_move (source, 5, &error));
  g_assert_error (error, G_IO_ERROR, G_IO_ERROR_NO_SPACE);
  g_clear_error (&error);
  g_assert_true (g_file_test (source, G_FILE_TEST_EXISTS));
  overflow = wallpaper_move (source, 6, &error);
  g_assert_no_error (error);
  g_assert_nonnull (overflow);
  g_assert_false (g_file_test (source, G_FILE_TEST_EXISTS));
  g_clear_pointer (&files, g_ptr_array_unref);
  files = wallpaper_catalog ();
  g_assert_cmpuint (files->len, ==, 6);
  g_assert_cmpuint (wallpaper_random_count (files), ==, 5);
  g_assert_cmpstr (g_ptr_array_index (files, 5), ==, overflow);
  g_assert_false (wallpaper_can_select (5, 5));
  g_assert_true (wallpaper_can_select (5, 6));
  for (guint i = 0; i < 50; i++)
    {
      g_autofree char *pick = wallpaper_pick (files, first);
      g_assert_cmpstr (pick, !=, first);
      g_assert_cmpstr (pick, !=, overflow);
    }
  g_print ("PASS: randomization, move, collision, fifth image, rejected/approved overflow, and random pool cap\n");
  return 0;
}
