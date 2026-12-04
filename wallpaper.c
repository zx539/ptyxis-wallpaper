/* Native add-on for the Fedora Ptyxis process. */
#include "gtk-abi.h"
#include "catalog.h"
#include "control.h"
#include <glib/gstdio.h>
#include <stdlib.h>

#define BG_WIDTH 1600
#define BG_HEIGHT 1200
#define PREVIEW_SIZE 160
#define ROWS_PER_PAGE 5
#define WARMUP_DELAY_MS 200

typedef enum { BACKGROUND, THUMBNAIL, WARMUP } ImageKind;

typedef struct {
  char *path;
  GWeakRef picture, shell;
  GCancellable *cancel;
  guint ticket, session;
  ImageKind kind;
} ImageRequest;

typedef struct {
  GBytes *pixels;
  guint width, height;
  GStatBuf stamp;
} Image;

typedef struct {
  char *path;
  GdkTexture *texture;
  GStatBuf stamp;
} CacheEntry;

typedef struct {
  GtkWidget *widget;
  char *path, *random_avoid;
  GHashTable *tried;
  GtkPicture *picture;
  gboolean mapped, assigned, painted;
  guint assigned_session;
  GObject *first_frame_clock;
  gulong first_frame_handler;
} Shell;

typedef struct {
  GWeakRef shell;
  GtkWindow *window;
  GtkBox *rows;
  GtkWidget *add, *back, *next, *random;
  GtkLabel *status;
  guint page;
} Gallery;

typedef struct {
  GWeakRef gallery, shell;
  GDBusMethodInvocation *invocation;
  GApplication *application;
  char *source;
  guint tabs;
  gboolean in_pool;
} Import;

typedef struct {
  GWeakRef first_shell;
  guint session;
} PoolLoad;

static char *previous_random;
static GSList *shells, *galleries;
static GPtrArray *pool;
static GHashTable *warm_attempted;
static GQueue cache = G_QUEUE_INIT, pending = G_QUEUE_INIT;
static ImageRequest *active_request;
static gboolean pool_loading, first_frame_seen, importing;
static guint revision, session, warm_source;

static void gallery_refresh (Gallery *gallery);
static void decode_next (void);
static gboolean shell_try_next (Shell *shell);

static void
image_free (Image *image)
{
  g_bytes_unref (image->pixels);
  g_free (image);
}

static Image *
decode_image (const char *path, guint width, guint height, GCancellable *cancel, GError **error)
{
  g_autofree char *w = g_strdup_printf ("%u", width);
  g_autofree char *h = g_strdup_printf ("%u", height);
  g_autoptr(GSubprocess) process = NULL;
  g_autoptr(GBytes) output = NULL, messages = NULL;
  gsize length;
  const guint8 *bytes;
  guint32 dimensions[2];
  Image *image;

  process = g_subprocess_new (G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_PIPE,
                             error, "/usr/bin/python3", "-I", WALLPAPER_DECODER, path, w, h, NULL);
  if (!process)
    return NULL;
  if (!g_subprocess_communicate (process, NULL, cancel, &output, &messages, error))
    {
      g_subprocess_force_exit (process);
      return NULL;
    }
  if (!g_subprocess_get_successful (process))
    {
      gsize size;
      const char *message = g_bytes_get_data (messages, &size);
      g_autofree char *details = g_utf8_make_valid (message ? message : "", MIN (size, 240));
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "无法读取图片：%s", g_strstrip (details));
      return NULL;
    }
  bytes = g_bytes_get_data (output, &length);
  if (length >= sizeof dimensions)
    {
      memcpy (dimensions, bytes, sizeof dimensions);
      dimensions[0] = GUINT32_FROM_LE (dimensions[0]);
      dimensions[1] = GUINT32_FROM_LE (dimensions[1]);
      if (dimensions[0] && dimensions[0] <= width && dimensions[1] && dimensions[1] <= height &&
          length == sizeof dimensions + (gsize)dimensions[0] * dimensions[1] * 4)
        {
          image = g_new (Image, 1);
          image->width = dimensions[0];
          image->height = dimensions[1];
          image->pixels = g_bytes_new_from_bytes (output, sizeof dimensions, length - sizeof dimensions);
          return image;
        }
    }
  g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "图片解码结果无效。");
  return NULL;
}

static gboolean
read_stamp (const char *path, GStatBuf *stamp)
{
  return g_lstat (path, stamp) == 0 && S_ISREG (stamp->st_mode);
}

static gboolean
file_unchanged (const char *path, const GStatBuf *before)
{
  GStatBuf now;
  return read_stamp (path, &now) && now.st_dev == before->st_dev && now.st_ino == before->st_ino &&
         now.st_size == before->st_size && now.st_mtim.tv_sec == before->st_mtim.tv_sec &&
         now.st_mtim.tv_nsec == before->st_mtim.tv_nsec && now.st_ctim.tv_sec == before->st_ctim.tv_sec &&
         now.st_ctim.tv_nsec == before->st_ctim.tv_nsec;
}

static void
cache_entry_free (CacheEntry *entry)
{
  g_free (entry->path);
  g_object_unref (entry->texture);
  g_free (entry);
}

static GdkTexture *
cached_texture (const char *path, gboolean touch)
{
  for (GList *link = cache.head; link != NULL; link = link->next)
    {
      CacheEntry *entry = link->data;
      if (g_str_equal (entry->path, path))
        {
          if (!file_unchanged (path, &entry->stamp))
            {
              g_queue_delete_link (&cache, link);
              cache_entry_free (entry);
              return NULL;
            }
          if (touch)
            {
              g_queue_unlink (&cache, link);
              g_queue_push_head_link (&cache, link);
            }
          return entry->texture;
        }
    }
  return NULL;
}

static void
cache_texture (const char *path, GdkTexture *texture, const GStatBuf *stamp)
{
  CacheEntry *entry = g_new (CacheEntry, 1);
  *entry = (CacheEntry){g_strdup (path), g_object_ref (texture), *stamp};
  g_queue_push_head (&cache, entry);
  if (cache.length > WALLPAPER_LIMIT)
    cache_entry_free (g_queue_pop_tail (&cache));
}

static ImageRequest *
request_new (const char *path, ImageKind kind, GtkPicture *picture, Shell *shell, guint ticket)
{
  ImageRequest *request = g_new0 (ImageRequest, 1);
  request->path = g_strdup (path);
  request->ticket = ticket;
  request->kind = kind;
  request->session = session;
  g_weak_ref_init (&request->picture, picture ? G_OBJECT (picture) : NULL);
  g_weak_ref_init (&request->shell, shell ? G_OBJECT (shell->widget) : NULL);
  return request;
}

static void
request_free (ImageRequest *request)
{
  g_weak_ref_clear (&request->picture);
  g_weak_ref_clear (&request->shell);
  g_clear_object (&request->cancel);
  g_free (request->path);
  g_free (request);
}

static gboolean
request_matches (GObject *picture, ImageRequest *request)
{
  return picture && GPOINTER_TO_UINT (g_object_get_data (picture, "ptyxis-wallpaper-ticket")) == request->ticket;
}

static void
decode_worker (GTask *task, gpointer source, gpointer data, GCancellable *cancel)
{
  ImageRequest *request = data;
  g_autoptr(GError) error = NULL;
  GStatBuf stamp;
  gboolean thumbnail = request->kind == THUMBNAIL;
  Image *image;
  (void)source;
  if (g_task_return_error_if_cancelled (task))
    return;
  if (!read_stamp (request->path, &stamp))
    {
      g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_NOT_FOUND, "壁纸文件已不在图库中。");
      return;
    }
  image = decode_image (request->path, thumbnail ? PREVIEW_SIZE : BG_WIDTH,
                        thumbnail ? PREVIEW_SIZE : BG_HEIGHT, cancel, &error);
  if (image && !file_unchanged (request->path, &stamp))
    {
      image_free (image);
      image = NULL;
      g_set_error_literal (&error, G_IO_ERROR, G_IO_ERROR_FAILED, "解码时壁纸文件已发生变化。");
    }
  if (image)
    {
      image->stamp = stamp;
      g_task_return_pointer (task, image, (GDestroyNotify)image_free);
    }
  else
    g_task_return_error (task, g_steal_pointer (&error));
}

static void
decode_done (GObject *source, GAsyncResult *result, gpointer unused)
{
  ImageRequest *request = g_task_get_task_data (G_TASK (result));
  g_autoptr(GObject) picture = g_weak_ref_get (&request->picture);
  g_autoptr(GError) error = NULL;
  Image *image = g_task_propagate_pointer (G_TASK (result), &error);
  (void)source; (void)unused;
  active_request = NULL;
  if (request->session == session)
    {
      gboolean cancelled = g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
      gboolean matched = request_matches (picture, request);
      if (image && (request->kind == WARMUP ? wallpaper_pool_contains (pool, request->path) :
                                             matched || request->kind == BACKGROUND))
        {
          GdkTexture *texture = gdk_memory_texture_new (image->width, image->height, WALL_RGBA8,
                                                        image->pixels, image->width * 4);
          if (matched)
            gtk_picture_set_paintable ((GtkPicture *)picture, (GdkPaintable *)texture);
          if (request->kind != THUMBNAIL)
            cache_texture (request->path, texture, &image->stamp);
          g_object_unref (texture);
        }
      else if (request->kind == WARMUP && cancelled)
        g_hash_table_remove (warm_attempted, request->path);
      else if (!image && !cancelled && matched)
        {
          g_autoptr(GObject) widget = g_weak_ref_get (&request->shell);
          Shell *shell = widget ? g_object_get_data (widget, "ptyxis-wallpaper-shell") : NULL;
          g_warning ("Ptyxis wallpaper: %s", error->message);
          if (!shell || !shell->tried || !shell_try_next (shell))
            gtk_widget_set_tooltip_text ((GtkWidget *)picture, error->message);
        }
    }
  if (image)
    image_free (image);
  decode_next ();
}

static void
start_decode (ImageRequest *request)
{
  request->cancel = g_cancellable_new ();
  g_autoptr(GTask) task = g_task_new (NULL, request->cancel, decode_done, NULL);
  active_request = request;
  g_task_set_task_data (task, request, (GDestroyNotify)request_free);
  g_task_run_in_thread (task, decode_worker);
}

static const char *
next_warm_path (void)
{
  for (guint i = 0; pool && i < pool->len; i++)
    {
      const char *path = pool->pdata[i];
      if (!g_hash_table_contains (warm_attempted, path) && !cached_texture (path, FALSE))
        return path;
    }
  return NULL;
}

static gboolean
warm_one (gpointer unused)
{
  const char *path = next_warm_path ();
  (void)unused;
  warm_source = 0;
  if (path && !active_request && g_queue_is_empty (&pending))
    {
      g_hash_table_add (warm_attempted, g_strdup (path));
      start_decode (request_new (path, WARMUP, NULL, NULL, 0));
    }
  return G_SOURCE_REMOVE;
}

static void
decode_next (void)
{
  ImageRequest *request;
  if (active_request)
    return;
  while ((request = g_queue_pop_head (&pending)))
    {
      g_autoptr(GObject) picture = g_weak_ref_get (&request->picture);
      if (request_matches (picture, request))
        {
          GdkTexture *texture = request->kind == BACKGROUND ? cached_texture (request->path, TRUE) : NULL;
          if (texture)
            gtk_picture_set_paintable ((GtkPicture *)picture, (GdkPaintable *)texture);
          else
            {
              start_decode (request);
              return;
            }
        }
      request_free (request);
    }
  if (first_frame_seen && !warm_source && next_warm_path ())
    warm_source = g_timeout_add_full (G_PRIORITY_LOW, WARMUP_DELAY_MS, warm_one, NULL, NULL);
}

static void
set_picture (GtkPicture *picture, const char *path, Shell *shell)
{
  GdkTexture *texture = path && shell ? cached_texture (path, TRUE) : NULL;
  guint ticket = ++revision;
  g_object_set_data (G_OBJECT (picture), "ptyxis-wallpaper-ticket", GUINT_TO_POINTER (ticket));
  gtk_widget_set_tooltip_text ((GtkWidget *)picture, NULL);
  gtk_picture_set_paintable (picture, (GdkPaintable *)texture);
  if (path && !texture)
    {
      ImageRequest *request = request_new (path, shell ? BACKGROUND : THUMBNAIL, picture, shell, ticket);
      g_clear_handle_id (&warm_source, g_source_remove);
      if (!shell)
        g_queue_push_tail (&pending, request);
      else
        {
          g_queue_push_head (&pending, request);
          if (active_request && active_request->kind == WARMUP && !g_str_equal (active_request->path, path))
            g_cancellable_cancel (active_request->cancel);
        }
      decode_next ();
    }
}

static void
stop_watching_first_frame (Shell *shell)
{
  if (shell->first_frame_clock)
    {
      g_clear_signal_handler (&shell->first_frame_handler, shell->first_frame_clock);
      g_clear_object (&shell->first_frame_clock);
    }
}

static void
shell_free (Shell *shell)
{
  shells = g_slist_remove (shells, shell);
  stop_watching_first_frame (shell);
  g_clear_pointer (&shell->tried, g_hash_table_unref);
  g_free (shell->random_avoid);
  g_free (shell->path);
  g_free (shell);
}

static void
shell_set_path (Shell *shell, char *path)
{
  g_free (shell->path);
  shell->path = path;
  shell->assigned = TRUE;
  shell->assigned_session = session;
  if (shell->mapped && shell->picture)
    set_picture (shell->picture, path, shell);
}

static void
shell_select_path (Shell *shell, const char *path)
{
  g_clear_pointer (&shell->tried, g_hash_table_unref);
  g_clear_pointer (&shell->random_avoid, g_free);
  shell_set_path (shell, g_strdup (path));
}

static gboolean
shell_try_next (Shell *shell)
{
  char *path = wallpaper_pool_pick (pool, shell->random_avoid, shell->tried);
  if (path)
    {
      g_hash_table_add (shell->tried, g_strdup (path));
      g_free (previous_random);
      previous_random = g_strdup (path);
    }
  shell_set_path (shell, path);
  return path != NULL;
}

static gboolean
shell_random (Shell *shell)
{
  g_clear_pointer (&shell->tried, g_hash_table_unref);
  g_free (shell->random_avoid);
  shell->random_avoid = g_strdup (shell->path ? shell->path : previous_random);
  shell->tried = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
  return shell_try_next (shell);
}

static GtkWidget *
find_tab_view (GObject *shell)
{
  return gtk_widget_get_ancestor ((GtkWidget *)shell, adw_tab_view_get_type ());
}

static guint
tab_count (GObject *shell)
{
  GtkWidget *view = find_tab_view (shell);
  return view ? (guint)adw_tab_view_get_n_pages ((AdwTabView *)view) : 0;
}

static VteTerminal *
find_terminal (GtkWidget *widget)
{
  if (G_TYPE_CHECK_INSTANCE_TYPE (widget, vte_terminal_get_type ()))
    return (VteTerminal *)widget;
  for (GtkWidget *child = gtk_widget_get_first_child (widget); child;
       child = gtk_widget_get_next_sibling (child))
    {
      VteTerminal *terminal = find_terminal (child);
      if (terminal)
        return terminal;
    }
  return NULL;
}

static Shell *
find_command_shell (int tty_fd)
{
  struct stat tty;
  if (fstat (tty_fd, &tty) != 0 || !S_ISCHR (tty.st_mode))
    return NULL;
  for (GSList *link = shells; link; link = link->next)
    {
      Shell *shell = link->data;
      VteTerminal *terminal;
      VtePty *pty;
      if (find_tab_view (G_OBJECT (shell->widget)) &&
          (terminal = find_terminal (shell->widget)) &&
          (pty = vte_terminal_get_pty (terminal)) &&
          pwall_pty_matches (vte_pty_get_fd (pty), &tty))
        return shell;
    }
  return NULL;
}

static char *
switch_from_command (int tty_fd, const char *name, GError **error)
{
  Shell *shell = find_command_shell (tty_fd);
  if (!shell)
    return NULL;
  if (!pool)
    g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_PENDING, "随机池正在初始化，请稍后重试。");
  else if (!*name)
    {
      if (pool->len > 0 && shell_random (shell))
        return g_filename_display_basename (shell->path);
      g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND, "当前随机池为空，请用 pwall pool add 挪入壁纸。");
    }
  else
    {
      g_autofree char *path = g_build_filename (wallpaper_dir (), name, NULL);
      if (strchr (name, '/') || !wallpaper_validate_source (path, NULL))
        g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND,
                             "没有匹配的壁纸。请用 pwall list 查看图库。");
      else if (!wallpaper_can_select (wallpaper_pool_contains (pool, path), tab_count (G_OBJECT (shell->widget))))
        g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_NO_SPACE,
                             "当前窗口至少要有六个标签，才能手动选用池外壁纸。");
      else
        {
          shell_select_path (shell, path);
          return g_filename_display_basename (path);
        }
    }
  return NULL;
}

static GVariant *
pool_from_command (int tty_fd, PwallPoolAction action, const char *first, const char *second, GError **error)
{
  GVariantBuilder entries = G_VARIANT_BUILDER_INIT (G_VARIANT_TYPE ("aay"));
  if (!find_command_shell (tty_fd))
    return NULL;
  if (!pool)
    {
      g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_PENDING, "随机池正在初始化，请稍后重试。");
      return NULL;
    }
  if (action == PWALL_POOL_LIST)
    {
      for (guint i = 0; i < pool->len; i++)
        {
          g_autofree char *name = g_path_get_basename (pool->pdata[i]);
          g_variant_builder_add_value (&entries, g_variant_new_bytestring (name));
        }
    }
  else
    {
      g_autofree char *path = g_build_filename (wallpaper_dir (), first, NULL);
      g_autofree char *replacement = *second ? g_build_filename (wallpaper_dir (), second, NULL) : NULL;
      const char *incoming = action == PWALL_POOL_ADD ? path : replacement;
      if ((incoming && !wallpaper_validate_source (incoming, error)) ||
          !wallpaper_pool_change (pool, action, path, replacement, error))
        return NULL;
      if (action != PWALL_POOL_ADD)
        {
          g_hash_table_remove (warm_attempted, path);
          if (active_request && active_request->kind == WARMUP && g_str_equal (active_request->path, path))
            g_cancellable_cancel (active_request->cancel);
        }
      for (GSList *link = galleries; link; link = link->next)
        gallery_refresh (link->data);
      decode_next ();
    }
  return g_variant_new ("(aay)", &entries);
}

static GObject *
active_shell (GWeakRef *hint)
{
  g_autoptr(GObject) shell = g_weak_ref_get (hint);
  g_autoptr(GObject) page = NULL, tab = NULL;
  GtkWidget *view = shell ? find_tab_view (shell) : NULL;
  if (view)
    {
      GtkWidget *child;
      g_object_get (view, "selected-page", &page, NULL);
      if (page)
        g_object_get (page, "child", &tab, NULL);
      child = tab ? gtk_widget_get_first_child ((GtkWidget *)tab) : NULL;
      if (child && g_object_get_data (G_OBJECT (child), "ptyxis-wallpaper-shell"))
        return g_object_ref (G_OBJECT (child));
    }
  return g_steal_pointer (&shell);
}

static void
weak_ref_free (GWeakRef *weak)
{
  g_weak_ref_clear (weak);
  g_free (weak);
}

static void
gallery_free (Gallery *gallery)
{
  galleries = g_slist_remove (galleries, gallery);
  g_weak_ref_clear (&gallery->shell);
  g_free (gallery);
}

static void
set_status (Gallery *gallery, const char *message)
{
  gtk_label_set_text (gallery->status, message);
}

static void
choose_wallpaper (GtkWidget *button, Gallery *gallery)
{
  g_autoptr(GObject) widget = g_weak_ref_get (&gallery->shell);
  const char *path = g_object_get_data (G_OBJECT (button), "wallpaper-path");
  Shell *shell;
  if (!widget)
    return;
  shell = g_object_get_data (widget, "ptyxis-wallpaper-shell");
  if (path)
    {
      if (!wallpaper_validate_source (path, NULL))
        {
          gallery_refresh (gallery);
          set_status (gallery, "这张图片已不在 ~/壁纸 中。");
          return;
        }
      if (!wallpaper_can_select (wallpaper_pool_contains (pool, path), tab_count (widget)))
        {
          gallery_refresh (gallery);
          set_status (gallery, "当前窗口至少要有六个标签，才能手动选用池外壁纸。");
          return;
        }
      shell_select_path (shell, path);
    }
  else if (pool && pool->len > 0)
    shell_random (shell);
  else
    return;
  gtk_window_destroy (gallery->window);
}

static void
change_page (GtkWidget *button, Gallery *gallery)
{
  if (button == gallery->next)
    gallery->page++;
  else if (gallery->page > 0)
    gallery->page--;
  gallery_refresh (gallery);
}

static void
import_free (Import *import)
{
  g_weak_ref_clear (&import->gallery);
  g_weak_ref_clear (&import->shell);
  g_clear_object (&import->invocation);
  if (import->application)
    {
      g_application_release (import->application);
      g_clear_object (&import->application);
    }
  g_free (import->source);
  g_free (import);
}

static void
move_worker (GTask *task, gpointer source, gpointer data, GCancellable *cancellable)
{
  Import *import = data;
  g_autoptr(GError) error = NULL;
  Image *validation;
  char *path = NULL;
  (void)source; (void)cancellable;
  validation = wallpaper_validate_source (import->source, &error)
    ? decode_image (import->source, PREVIEW_SIZE, PREVIEW_SIZE, NULL, &error) : NULL;
  if (validation)
    {
      image_free (validation);
      path = wallpaper_move (import->source, import->tabs, import->in_pool, &error);
    }
  if (path)
    g_task_return_pointer (task, path, g_free);
  else
    g_task_return_error (task, g_steal_pointer (&error));
}

static void
move_done (GObject *source, GAsyncResult *result, gpointer unused)
{
  Import *import = g_task_get_task_data (G_TASK (result));
  g_autoptr(GObject) window = g_weak_ref_get (&import->gallery);
  g_autoptr(GObject) widget = g_weak_ref_get (&import->shell);
  g_autoptr(GError) error = NULL;
  g_autofree char *path = g_task_propagate_pointer (G_TASK (result), &error);
  Gallery *gallery = window ? g_object_get_data (window, "ptyxis-wallpaper-gallery") : NULL;
  (void)source; (void)unused;
  importing = FALSE;
  if (path && widget)
    shell_select_path (g_object_get_data (widget, "ptyxis-wallpaper-shell"), path);
  if (gallery)
    {
      gallery_refresh (gallery);
      set_status (gallery, path ? "已应用 ~/壁纸 中的图片。" : error->message);
    }
  if (import->invocation)
    {
      GDBusMethodInvocation *invocation = g_steal_pointer (&import->invocation);
      if (path)
        {
          g_autofree char *name = g_filename_display_basename (path);
          g_dbus_method_invocation_return_value (invocation, g_variant_new ("(s)", name));
        }
      else
        g_dbus_method_invocation_return_dbus_error (invocation, PWALL_REJECTED, error->message);
    }
}

static void
start_import (GObject *widget, GObject *window, const char *path, GDBusMethodInvocation *invocation)
{
  g_autoptr(GTask) task = g_task_new (NULL, NULL, move_done, NULL);
  Import *import = g_new0 (Import, 1);
  g_weak_ref_init (&import->gallery, window);
  g_weak_ref_init (&import->shell, widget);
  import->invocation = invocation;
  import->source = g_canonicalize_filename (path, NULL);
  import->in_pool = wallpaper_pool_contains (pool, import->source);
  import->tabs = tab_count (widget);
  importing = TRUE;
  if (g_application_get_default ())
    {
      import->application = g_object_ref (g_application_get_default ());
      g_application_hold (import->application);
    }
  g_task_set_task_data (task, import, (GDestroyNotify)import_free);
  g_task_run_in_thread (task, move_worker);
}

static void
add_from_command (int tty_fd, const char *path, GDBusMethodInvocation *invocation)
{
  Shell *shell = find_command_shell (tty_fd);
  if (!shell)
    g_dbus_method_invocation_return_dbus_error (invocation, PWALL_NO_TAB, "此进程没有对应的标签页。");
  else if (importing)
    g_dbus_method_invocation_return_dbus_error (invocation, PWALL_REJECTED, "正在导入另一张壁纸。");
  else
    start_import (G_OBJECT (shell->widget), NULL, path, invocation);
}

static void
file_chosen (GObject *source, GAsyncResult *result, gpointer data)
{
  GWeakRef *weak = data;
  g_autoptr(GObject) window = g_weak_ref_get (weak);
  g_autoptr(GError) error = NULL;
  g_autoptr(GFile) file = gtk_file_dialog_open_finish ((GtkFileDialog *)source, result, &error);
  Gallery *gallery = window ? g_object_get_data (window, "ptyxis-wallpaper-gallery") : NULL;
  weak_ref_free (weak);
  if (gallery)
    {
      g_autoptr(GObject) widget = g_weak_ref_get (&gallery->shell);
      g_autofree char *path = file ? g_file_get_path (file) : NULL;
      gallery_refresh (gallery);
      if (!file || !widget)
        return;
      if (!path || importing)
        {
          set_status (gallery, importing ? "正在导入另一张壁纸。" : "只能将本地图片移入 ~/壁纸。");
          return;
        }
      start_import (widget, window, path, NULL);
      gallery_refresh (gallery);
      set_status (gallery, "正在验证并移动图片…");
    }
}

static void
add_wallpaper (GtkWidget *button, Gallery *gallery)
{
  GtkFileDialog *dialog;
  GtkFileFilter *filter;
  GWeakRef *weak;
  g_autoptr(GFile) folder = g_file_new_for_path (wallpaper_dir ());
  g_autoptr(GListStore) filters = NULL;
  if (importing)
    return;
  dialog = gtk_file_dialog_new ();
  filter = gtk_file_filter_new ();
  filters = g_list_store_new (G_OBJECT_TYPE (filter));
  gtk_file_filter_set_name (filter, "图片");
  for (guint i = 0; wallpaper_suffixes[i]; i++)
    gtk_file_filter_add_suffix (filter, wallpaper_suffixes[i]);
  g_list_store_append (filters, filter);
  gtk_file_dialog_set_filters (dialog, G_LIST_MODEL (filters));
  gtk_file_dialog_set_title (dialog, "选择图片，移入 ~/壁纸");
  gtk_file_dialog_set_accept_label (dialog, "移动并应用");
  if (g_file_query_exists (folder, NULL))
    gtk_file_dialog_set_initial_folder (dialog, folder);
  gtk_widget_set_sensitive (button, FALSE);
  weak = g_new0 (GWeakRef, 1);
  g_weak_ref_init (weak, G_OBJECT (gallery->window));
  gtk_file_dialog_open (dialog, gallery->window, NULL, file_chosen, weak);
  g_object_unref (filter);
  g_object_unref (dialog);
}

static void
gallery_refresh (Gallery *gallery)
{
  g_autoptr(GPtrArray) catalog = wallpaper_catalog ();
  g_autoptr(GObject) widget = g_weak_ref_get (&gallery->shell);
  guint tabs = widget ? tab_count (widget) : 0;
  guint pages = MAX (1u, (catalog->len + ROWS_PER_PAGE - 1) / ROWS_PER_PAGE);
  Shell *shell = widget ? g_object_get_data (widget, "ptyxis-wallpaper-shell") : NULL;
  GtkWidget *row;
  g_autofree char *message = NULL;
  gallery->page = MIN (pages - 1, gallery->page);
  while ((row = gtk_widget_get_first_child ((GtkWidget *)gallery->rows)))
    gtk_box_remove (gallery->rows, row);
  for (guint i = gallery->page * ROWS_PER_PAGE; i < MIN (catalog->len, (gallery->page + 1) * ROWS_PER_PAGE); i++)
    {
      const char *path = g_ptr_array_index (catalog, i);
      g_autofree char *name = g_filename_display_basename (path);
      gboolean selected = shell && g_strcmp0 (shell->path, path) == 0;
      gboolean in_pool = wallpaper_pool_contains (pool, path);
      g_autofree char *title = g_strdup_printf ("%s%s%s", selected ? "✓ " : "", name,
                                                in_pool ? "  ·  随机池" : "  ·  池外壁纸");
      GtkWidget *button = gtk_button_new ();
      GtkWidget *content = gtk_box_new (WALL_HORIZONTAL, 12);
      GtkWidget *picture = gtk_picture_new ();
      GtkWidget *label = gtk_label_new (title);
      gtk_widget_set_size_request (picture, 104, 62);
      gtk_picture_set_content_fit ((GtkPicture *)picture, WALL_COVER);
      gtk_label_set_wrap ((GtkLabel *)label, TRUE);
      gtk_label_set_xalign ((GtkLabel *)label, 0);
      gtk_widget_set_hexpand (label, TRUE);
      gtk_box_append ((GtkBox *)content, picture);
      gtk_box_append ((GtkBox *)content, label);
      gtk_button_set_child (button, content);
      gtk_widget_set_sensitive (button, widget && !importing && wallpaper_can_select (in_pool, tabs));
      g_object_set_data_full (G_OBJECT (button), "wallpaper-path", g_strdup (path), g_free);
      g_signal_connect (button, "clicked", G_CALLBACK (choose_wallpaper), gallery);
      gtk_box_append (gallery->rows, button);
      set_picture ((GtkPicture *)picture, path, NULL);
    }
  gtk_widget_set_sensitive (gallery->add, widget && !importing && wallpaper_can_import (catalog->len, tabs));
  gtk_widget_set_sensitive (gallery->random, widget && !importing && pool && pool->len > 0);
  gtk_widget_set_sensitive (gallery->back, gallery->page > 0);
  gtk_widget_set_sensitive (gallery->next, gallery->page + 1 < pages);
  message = g_strdup_printf ("~/壁纸：%u 张 · 随机池：%u 张 · 第 %u/%u 页%s",
                             catalog->len, pool ? pool->len : 0, gallery->page + 1, pages,
                             tabs <= WALLPAPER_LIMIT ? "\n当前窗口开到六个标签后，可手动选用池外壁纸。" : "");
  set_status (gallery, message);
}

static void
manage_wallpapers (GSimpleAction *action, GVariant *parameter, gpointer data)
{
  GWeakRef *target = data;
  g_autoptr(GObject) widget = active_shell (target);
  GtkRoot *parent;
  GtkWidget *layout, *toolbar, *scroll;
  Gallery *gallery;
  (void)action; (void)parameter;
  if (!widget || !gtk_widget_get_mapped ((GtkWidget *)widget) || !(parent = gtk_widget_get_root ((GtkWidget *)widget)))
    return;

  gallery = g_new0 (Gallery, 1);
  galleries = g_slist_prepend (galleries, gallery);
  g_weak_ref_init (&gallery->shell, widget);
  gallery->window = (GtkWindow *)gtk_window_new ();
  g_object_set_data_full (G_OBJECT (gallery->window), "ptyxis-wallpaper-gallery", gallery, (GDestroyNotify)gallery_free);
  gtk_window_set_title (gallery->window, "Ptyxis · 壁纸");
  gtk_window_set_transient_for (gallery->window, (GtkWindow *)parent);
  gtk_window_set_destroy_with_parent (gallery->window, TRUE);
  gtk_window_set_modal (gallery->window, TRUE);
  gtk_window_set_default_size (gallery->window, 510, 500);
  layout = gtk_box_new (WALL_VERTICAL, 10);
  gtk_widget_add_css_class (layout, "ptyxis-wallpaper-gallery");
  gtk_window_set_child (gallery->window, layout);
  scroll = gtk_scrolled_window_new ();
  gtk_widget_set_vexpand (scroll, TRUE);
  gtk_scrolled_window_set_policy ((GtkScrolledWindow *)scroll, WALL_NEVER, WALL_AUTOMATIC);
  gtk_box_append ((GtkBox *)layout, scroll);
  gallery->rows = (GtkBox *)gtk_box_new (WALL_VERTICAL, 6);
  gtk_scrolled_window_set_child ((GtkScrolledWindow *)scroll, (GtkWidget *)gallery->rows);
  gallery->status = (GtkLabel *)gtk_label_new (NULL);
  gtk_label_set_xalign (gallery->status, 0);
  gtk_label_set_wrap (gallery->status, TRUE);
  gtk_box_append ((GtkBox *)layout, (GtkWidget *)gallery->status);
  toolbar = gtk_box_new (WALL_HORIZONTAL, 6);
  gtk_box_append ((GtkBox *)layout, toolbar);
  gallery->back = gtk_button_new_with_label ("上一页");
  gallery->next = gtk_button_new_with_label ("下一页");
  gallery->random = gtk_button_new_with_label ("随机换一张");
  gallery->add = gtk_button_new_with_label ("导入并应用…");
  gtk_box_append ((GtkBox *)toolbar, gallery->back);
  gtk_box_append ((GtkBox *)toolbar, gallery->next);
  gtk_box_append ((GtkBox *)toolbar, gallery->random);
  gtk_box_append ((GtkBox *)toolbar, gallery->add);
  g_signal_connect (gallery->back, "clicked", G_CALLBACK (change_page), gallery);
  g_signal_connect (gallery->next, "clicked", G_CALLBACK (change_page), gallery);
  g_signal_connect (gallery->random, "clicked", G_CALLBACK (choose_wallpaper), gallery);
  g_signal_connect (gallery->add, "clicked", G_CALLBACK (add_wallpaper), gallery);
  gallery_refresh (gallery);
  gtk_window_present (gallery->window);
}

static void
pool_load_free (PoolLoad *load)
{
  g_weak_ref_clear (&load->first_shell);
  g_free (load);
}

static void
load_pool_worker (GTask *task, gpointer source, gpointer data, GCancellable *cancel)
{
  g_autoptr(GPtrArray) catalog = wallpaper_catalog ();
  (void)source; (void)data; (void)cancel;
  g_task_return_pointer (task, wallpaper_pool_sample (catalog), (GDestroyNotify)g_ptr_array_unref);
}

static void
load_pool_done (GObject *source, GAsyncResult *result, gpointer unused)
{
  PoolLoad *load = g_task_get_task_data (G_TASK (result));
  g_autoptr(GPtrArray) choices = g_task_propagate_pointer (G_TASK (result), NULL);
  g_autoptr(GObject) first = NULL;
  Shell *shell;
  (void)source; (void)unused;
  if (load->session != session)
    return;
  pool_loading = FALSE;
  pool = g_steal_pointer (&choices);
  warm_attempted = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
  first = g_weak_ref_get (&load->first_shell);
  shell = first ? g_object_get_data (first, "ptyxis-wallpaper-shell") : NULL;
  if (shell && shell->mapped && shell->painted && !shell->assigned)
    shell_random (shell);
  for (GSList *link = shells; link; link = link->next)
    {
      shell = link->data;
      if (shell->mapped && shell->painted && !shell->assigned)
        shell_random (shell);
    }
  for (GSList *link = galleries; link; link = link->next)
    gallery_refresh (link->data);
  decode_next ();
}

static void
terminal_window_removed (GtkApplication *app, GtkWindow *window, gpointer unused)
{
  GType terminal_window_type = g_type_from_name ("PtyxisWindow");
  (void)unused;
  if (!G_TYPE_CHECK_INSTANCE_TYPE (window, terminal_window_type))
    return;
  for (const GList *link = gtk_application_get_windows (app); link; link = link->next)
    if (G_TYPE_CHECK_INSTANCE_TYPE (link->data, terminal_window_type))
      return;

  /* GTK may keep the application alive (e.g. a preferences window is open). */
  session++;
  pool_loading = first_frame_seen = FALSE;
  g_clear_pointer (&pool, g_ptr_array_unref);
  g_clear_pointer (&previous_random, g_free);
  g_clear_pointer (&warm_attempted, g_hash_table_unref);
  g_clear_handle_id (&warm_source, g_source_remove);
  g_queue_clear_full (&pending, (GDestroyNotify)request_free);
  g_queue_clear_full (&cache, (GDestroyNotify)cache_entry_free);
  if (active_request)
    g_cancellable_cancel (active_request->cancel);
}

static void
ensure_pool (Shell *shell, GtkRoot *root)
{
  GtkApplication *app = gtk_window_get_application ((GtkWindow *)root);
  if (app && !g_object_get_data (G_OBJECT (app), "ptyxis-wallpaper-window-watch"))
    {
      g_signal_connect_after (app, "window-removed", G_CALLBACK (terminal_window_removed), NULL);
      g_object_set_data (G_OBJECT (app), "ptyxis-wallpaper-window-watch", GINT_TO_POINTER (TRUE));
    }
  if (!pool && !pool_loading && app)
    {
      PoolLoad *load = g_new0 (PoolLoad, 1);
      g_autoptr(GTask) task = g_task_new (NULL, NULL, load_pool_done, NULL);
      pool_loading = TRUE;
      load->session = session;
      g_weak_ref_init (&load->first_shell, G_OBJECT (shell->widget));
      g_task_set_task_data (task, load, (GDestroyNotify)pool_load_free);
      g_task_run_in_thread (task, load_pool_worker);
    }
}

static void
first_frame_painted (GdkFrameClock *clock, Shell *shell)
{
  (void)clock;
  stop_watching_first_frame (shell);
  shell->painted = first_frame_seen = TRUE;
  if (pool && !shell->assigned)
    shell_random (shell);
  decode_next ();
}

static void
watch_first_frame (Shell *shell)
{
  GdkFrameClock *clock = gtk_widget_get_frame_clock (shell->widget);
  if (!clock)
    first_frame_painted (NULL, shell);
  else
    {
      shell->first_frame_clock = g_object_ref (G_OBJECT (clock));
      shell->first_frame_handler = g_signal_connect (clock, "after-paint", G_CALLBACK (first_frame_painted), shell);
      gtk_widget_queue_draw (shell->widget);
    }
}

static void
shell_map (GtkWidget *widget, Shell *shell)
{
  GtkWidget *overlay = gtk_widget_get_first_child (widget);
  GtkRoot *root = gtk_widget_get_root (widget);
  if (!shell->picture && overlay)
    for (GtkWidget *child = gtk_widget_get_first_child (overlay); child; child = gtk_widget_get_next_sibling (child))
      if (gtk_widget_has_css_class (child, "ptyxis-wallpaper-picture"))
        {
          shell->picture = (GtkPicture *)child;
          break;
        }
  if (root)
    {
      GWeakRef *weak = g_object_get_data (G_OBJECT (root), "ptyxis-wallpaper-action-target");
      if (!weak)
        {
          g_autoptr(GSimpleActionGroup) actions = g_simple_action_group_new ();
          g_autoptr(GSimpleAction) manage = g_simple_action_new ("manage", NULL);
          weak = g_new0 (GWeakRef, 1);
          g_weak_ref_init (weak, G_OBJECT (widget));
          g_object_set_data_full (G_OBJECT (root), "ptyxis-wallpaper-action-target", weak, (GDestroyNotify)weak_ref_free);
          g_signal_connect (manage, "activate", G_CALLBACK (manage_wallpapers), weak);
          g_action_map_add_action (G_ACTION_MAP (actions), G_ACTION (manage));
          gtk_widget_insert_action_group ((GtkWidget *)root, "wallpaper", G_ACTION_GROUP (actions));
        }
      else
        g_weak_ref_set (weak, G_OBJECT (widget));
    }
  pwall_start_control (switch_from_command, add_from_command, pool_from_command);
  shell->mapped = TRUE;
  if (shell->assigned && shell->assigned_session != session)
    {
      /* Ptyxis can retain a detached tab widget independently of its window. */
      g_clear_pointer (&shell->tried, g_hash_table_unref);
      g_clear_pointer (&shell->random_avoid, g_free);
      g_clear_pointer (&shell->path, g_free);
      shell->assigned = shell->painted = FALSE;
    }
  if (root)
    ensure_pool (shell, root);
  if (shell->assigned && shell->picture && shell->path)
    set_picture (shell->picture, shell->path, shell);
  /* Even a cached image must be composed. Give a new tab one plain frame. */
  if (!shell->painted)
    watch_first_frame (shell);
  else if (!shell->assigned && pool)
    shell_random (shell);
}

static void
shell_unmap (GtkWidget *widget, Shell *shell)
{
  (void)widget;
  shell->mapped = FALSE;
  stop_watching_first_frame (shell);
  if (shell->picture)
    set_picture (shell->picture, NULL, shell);
}

static void
shell_init (GTypeInstance *instance, gpointer klass)
{
  Shell *shell = g_new0 (Shell, 1);
  (void)klass;
  shell->widget = (GtkWidget *)instance;
  shells = g_slist_prepend (shells, shell);
  g_object_set_data_full (G_OBJECT (instance), "ptyxis-wallpaper-shell", shell, (GDestroyNotify)shell_free);
  g_signal_connect (instance, "map", G_CALLBACK (shell_map), shell);
  g_signal_connect (instance, "unmap", G_CALLBACK (shell_unmap), shell);
}

static void __attribute__((constructor))
register_wallpaper_shell (void)
{
  GType parent = gtk_box_get_type ();
  GTypeQuery query;
  /* The module is for this launch only; don't inject it into child shells. */
  const char *previous = g_getenv ("PTYXIS_WALLPAPER_SAVED_PRELOAD");
  if (previous && *previous)
    g_setenv ("LD_PRELOAD", previous, TRUE);
  else if (previous)
    g_unsetenv ("LD_PRELOAD");
  g_unsetenv ("PTYXIS_WALLPAPER_SAVED_PRELOAD");
  g_type_query (parent, &query);
  g_type_register_static_simple (parent, "PtyxisWallpaperShell", query.class_size, NULL,
                                 query.instance_size, shell_init, 0);
}
