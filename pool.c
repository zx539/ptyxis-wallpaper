#include "pool.h"
#include "catalog.h"

GPtrArray *
wallpaper_pool_sample (GPtrArray *catalog)
{
  GPtrArray *pool = g_ptr_array_new_with_free_func (g_free);
  /* Reservoir sampling: choose a uniform subset without reordering the catalog. */
  for (guint i = 0; i < catalog->len; i++)
    {
      const char *path = g_ptr_array_index (catalog, i);
      if (i < WALLPAPER_LIMIT)
        g_ptr_array_add (pool, g_strdup (path));
      else
        {
          guint slot = g_random_int_range (0, i + 1);
          if (slot < WALLPAPER_LIMIT)
            {
              g_free (pool->pdata[slot]);
              pool->pdata[slot] = g_strdup (path);
            }
        }
    }
  return pool;
}

gboolean
wallpaper_pool_contains (GPtrArray *pool, const char *path)
{
  return pool && g_ptr_array_find_with_equal_func (pool, path, g_str_equal, NULL);
}

char *
wallpaper_pool_pick (GPtrArray *pool, const char *previous, GHashTable *tried)
{
  const char *candidates[WALLPAPER_LIMIT];
  const char *repeated = NULL;
  guint n = 0;
  for (guint i = 0; pool && i < pool->len; i++)
    {
      const char *path = g_ptr_array_index (pool, i);
      if (tried && g_hash_table_contains (tried, path))
        continue;
      if (g_strcmp0 (path, previous) == 0)
        repeated = path;
      else
        candidates[n++] = path;
    }
  return g_strdup (n ? candidates[g_random_int_range (0, n)] : repeated);
}

gboolean
wallpaper_pool_change (GPtrArray *pool, PwallPoolAction action,
                       const char *first, const char *second, GError **error)
{
  guint slot = 0;
  gboolean member = g_ptr_array_find_with_equal_func (pool, first, g_str_equal, &slot);
  if (action != PWALL_POOL_ADD && !member)
    g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND, "这张壁纸不在当前随机池中。");
  else if ((action == PWALL_POOL_ADD && member) ||
           (action == PWALL_POOL_REPLACE && wallpaper_pool_contains (pool, second)))
    g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_EXISTS, "要挪入的壁纸已在当前随机池中。");
  else if (action == PWALL_POOL_ADD && pool->len >= WALLPAPER_LIMIT)
    g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_NO_SPACE, "随机池已有五张壁纸，请用 pwall pool replace 替换一张。");
  else if (action == PWALL_POOL_ADD)
    {
      g_ptr_array_add (pool, g_strdup (first));
      return TRUE;
    }
  else if (action == PWALL_POOL_REMOVE)
    {
      g_ptr_array_remove_index (pool, slot);
      return TRUE;
    }
  else if (action == PWALL_POOL_REPLACE)
    {
      g_free (pool->pdata[slot]);
      pool->pdata[slot] = g_strdup (second);
      return TRUE;
    }
  else
    g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT, "随机池操作无效。");
  return FALSE;
}
