#pragma once
#include <gio/gio.h>

#define WALLPAPER_LIMIT 5
const char *wallpaper_dir (void);
extern const char *const wallpaper_suffixes[];
GPtrArray *wallpaper_catalog (void);
guint wallpaper_random_count (GPtrArray *catalog);
char *wallpaper_pick (GPtrArray *catalog, const char *previous);
gboolean wallpaper_can_import (guint count, guint tabs);
gboolean wallpaper_can_select (guint index, guint tabs);
gboolean wallpaper_validate_source (const char *path, GError **error);
char *wallpaper_move (const char *source, guint tabs, GError **error);
