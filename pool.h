#pragma once
#include <gio/gio.h>

typedef enum {
  PWALL_POOL_LIST,
  PWALL_POOL_ADD,
  PWALL_POOL_REMOVE,
  PWALL_POOL_REPLACE,
} PwallPoolAction;

GPtrArray *wallpaper_pool_sample (GPtrArray *catalog);
gboolean wallpaper_pool_contains (GPtrArray *pool, const char *path);
char *wallpaper_pool_pick (GPtrArray *pool, const char *previous, GHashTable *tried);
gboolean wallpaper_pool_change (GPtrArray *pool, PwallPoolAction action,
                                 const char *first, const char *second, GError **error);
