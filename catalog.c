#include "catalog.h"
#include <glib/gstdio.h>

const char *const wallpaper_suffixes[] = {"png", "jpg", "jpeg", "webp", "gif", "bmp", "tif", "tiff", NULL};

const char *
wallpaper_dir (void)
{
  static gsize path;
  if (g_once_init_enter (&path))
    g_once_init_leave (&path, (gsize)g_build_filename (g_get_home_dir (), "壁纸", NULL));
  return (const char *)path;
}

static gboolean
supported (const char *name)
{
  const char *dot = strrchr (name, '.');
  if (name[0] != '.' && dot != NULL)
    for (guint i = 0; wallpaper_suffixes[i]; i++)
      if (g_ascii_strcasecmp (dot + 1, wallpaper_suffixes[i]) == 0)
        return TRUE;
  return FALSE;
}

static char *
extras_path (void)
{
  return g_build_filename (g_get_user_config_dir (), "ptyxis", "image-background", "extra-wallpapers.ini", NULL);
}

static GKeyFile *
load_extras (void)
{
  GKeyFile *keys = g_key_file_new ();
  g_autofree char *path = extras_path ();
  g_key_file_load_from_file (keys, path, G_KEY_FILE_NONE, NULL);
  return keys;
}

static char *
extra_key (const char *path)
{
  g_autofree char *name = g_path_get_basename (path);
  return g_compute_checksum_for_string (G_CHECKSUM_SHA256, name, -1);
}

static gboolean
record_extra (const char *path, GError **error)
{
  g_autoptr(GKeyFile) keys = load_extras ();
  g_autofree char *name = extras_path ();
  g_autofree char *directory = g_path_get_dirname (name);
  g_autofree char *key = extra_key (path);
  if (g_mkdir_with_parents (directory, 0700) != 0)
    {
      g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_FAILED, "无法创建 Ptyxis 壁纸配置目录。");
      return FALSE;
    }
  g_key_file_set_boolean (keys, "Extras", key, TRUE);
  return g_key_file_save_to_file (keys, name, error);
}

static gint
by_name (gconstpointer a, gconstpointer b)
{
  return strcmp (*(const char * const *)a, *(const char * const *)b);
}

GPtrArray *
wallpaper_catalog (void)
{
  GPtrArray *files = g_ptr_array_new_with_free_func (g_free);
  g_autoptr(GPtrArray) extras = g_ptr_array_new_with_free_func (g_free);
  g_autoptr(GKeyFile) keys = load_extras ();
  g_autoptr(GDir) dir = g_dir_open (wallpaper_dir (), 0, NULL);
  const char *name;

  if (dir == NULL)
    return files;
  while ((name = g_dir_read_name (dir)))
    {
      g_autofree char *path = NULL;
      g_autofree char *key = NULL;
      GStatBuf info;
      if (!supported (name))
        continue;
      path = g_build_filename (wallpaper_dir (), name, NULL);
      if (g_lstat (path, &info) != 0 || !S_ISREG (info.st_mode))
        continue;
      key = extra_key (path);
      g_ptr_array_add (g_key_file_get_boolean (keys, "Extras", key, NULL) ? extras : files,
                       g_steal_pointer (&path));
    }
  g_ptr_array_sort (files, by_name);
  g_ptr_array_sort (extras, by_name);
  g_ptr_array_extend_and_steal (files, g_steal_pointer (&extras));
  return files;
}

guint
wallpaper_random_count (GPtrArray *catalog)
{
  return MIN (catalog->len, WALLPAPER_LIMIT);
}

char *
wallpaper_pick (GPtrArray *catalog, const char *previous)
{
  guint n = wallpaper_random_count (catalog);
  guint excluded = n;
  guint index;
  if (n == 0)
    return NULL;
  for (guint i = 0; i < n && n > 1; i++)
    if (g_strcmp0 (previous, g_ptr_array_index (catalog, i)) == 0)
      excluded = i;
  index = g_random_int_range (0, n - (excluded < n));
  if (index >= excluded)
    index++;
  return g_strdup (g_ptr_array_index (catalog, index));
}

gboolean
wallpaper_can_import (guint count, guint tabs)
{
  return count < WALLPAPER_LIMIT || tabs > WALLPAPER_LIMIT;
}

gboolean
wallpaper_can_select (guint index, guint tabs)
{
  return index < WALLPAPER_LIMIT || tabs > WALLPAPER_LIMIT;
}

gboolean
wallpaper_validate_source (const char *path, GError **error)
{
  g_autofree char *base = g_path_get_basename (path);
  GStatBuf info;
  if (!supported (base) || g_lstat (path, &info) != 0 || !S_ISREG (info.st_mode))
    {
      g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT, "请选择一张受支持的本地图片文件。");
      return FALSE;
    }
  return TRUE;
}

char *
wallpaper_move (const char *source, guint tabs, GError **error)
{
  g_autoptr(GPtrArray) catalog = wallpaper_catalog ();
  g_autofree char *path = g_canonicalize_filename (source, NULL);
  g_autofree char *base = g_path_get_basename (path);
  g_autofree char *parent = g_path_get_dirname (path);
  g_autoptr(GFile) file = g_file_new_for_path (path);
  const char *suffix = strrchr (base, '.');
  if (!wallpaper_validate_source (path, error))
    return NULL;
  if (g_str_equal (parent, wallpaper_dir ()))
    {
      for (guint i = 0; i < catalog->len; i++)
        if (g_str_equal (path, g_ptr_array_index (catalog, i)))
          {
            if (wallpaper_can_select (i, tabs))
              return g_steal_pointer (&path);
            break;
          }
      g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_NO_SPACE, "额外壁纸仅在当前窗口超过五个标签页时可手动选用。");
      return NULL;
    }
  if (!wallpaper_can_import (catalog->len, tabs))
    {
      g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_NO_SPACE, "已达到五张壁纸。当前窗口超过五个标签页时，可以导入并手动选用额外壁纸。");
      return NULL;
    }
  if (g_mkdir_with_parents (wallpaper_dir (), 0700) != 0)
    {
      g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_FAILED, "无法创建 ~/壁纸 目录。");
      return NULL;
    }
  for (guint attempt = 1; attempt <= 1000; attempt++)
    {
      g_autoptr(GFile) destination = NULL;
      g_autoptr(GError) move_error = NULL;
      g_autofree char *name = attempt == 1 ? g_strdup (base)
        : g_strdup_printf ("%.*s (%u)%s", (int)(suffix - base), base, attempt, suffix);
      g_autofree char *target = g_build_filename (wallpaper_dir (), name, NULL);
      destination = g_file_new_for_path (target);
      if (g_file_query_exists (destination, NULL))
        continue;
      if (catalog->len >= WALLPAPER_LIMIT && !record_extra (target, error))
        return NULL;
      if (g_file_move (file, destination, G_FILE_COPY_NOFOLLOW_SYMLINKS, NULL, NULL, NULL, &move_error))
        return g_steal_pointer (&target);
      if (!g_error_matches (move_error, G_IO_ERROR, G_IO_ERROR_EXISTS))
        {
          g_propagate_error (error, g_steal_pointer (&move_error));
          return NULL;
        }
    }
  g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_EXISTS, "无法找到可用的壁纸文件名。");
  return NULL;
}
