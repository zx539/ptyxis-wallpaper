/* Native add-on for the Fedora Ptyxis process. */
#include "gtk-abi.h"
#include "catalog.h"
#include "control.h"
#include <stdlib.h>

#define BG_WIDTH 1600
#define BG_HEIGHT 1200
#define PREVIEW_SIZE 160
#define ROWS_PER_PAGE 5

typedef struct {
  char *path;
  GWeakRef picture;
  guint ticket;
  gboolean thumbnail;
} ImageRequest;

typedef struct {
  GBytes *pixels;
  guint width, height;
} Image;

typedef struct {
  char *path;
  GdkTexture *texture;
} CacheEntry;

typedef struct {
  GtkWidget *widget;
  char *path;
  GtkPicture *picture;
  gboolean mapped;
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
} Import;

static char *previous_random;
static GSList *shells;
static GQueue cache = G_QUEUE_INIT, pending = G_QUEUE_INIT;
static gboolean decoding, importing;
static guint revision, visible_shells;

static void gallery_refresh (Gallery *gallery);
static void decode_next (void);

static void
image_free (Image *image)
{
  g_bytes_unref (image->pixels);
  g_free (image);
}

static Image *
decode_image (const char *path, guint width, guint height, GError **error)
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
  if (!process || !g_subprocess_communicate (process, NULL, NULL, &output, &messages, error))
    return NULL;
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

static GdkTexture *
cached_texture (const char *path)
{
  for (GList *link = cache.head; link != NULL; link = link->next)
    {
      CacheEntry *entry = link->data;
      if (g_str_equal (entry->path, path))
        {
          g_queue_unlink (&cache, link);
          g_queue_push_head_link (&cache, link);
          return entry->texture;
        }
    }
  return NULL;
}

static void
cache_entry_free (CacheEntry *entry)
{
  g_free (entry->path);
  g_object_unref (entry->texture);
  g_free (entry);
}

static void
cache_texture (const char *path, GdkTexture *texture)
{
  CacheEntry *entry = g_new (CacheEntry, 1);
  *entry = (CacheEntry){g_strdup (path), g_object_ref (texture)};
  g_queue_push_head (&cache, entry);
  if (cache.length > WALLPAPER_LIMIT)
    cache_entry_free (g_queue_pop_tail (&cache));
}

static gboolean
clear_idle_cache (gpointer unused)
{
  (void)unused;
  if (visible_shells == 0)
    g_queue_clear_full (&cache, (GDestroyNotify)cache_entry_free);
  return G_SOURCE_REMOVE;
}

static void
request_free (ImageRequest *request)
{
  g_weak_ref_clear (&request->picture);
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
  Image *image = decode_image (request->path, request->thumbnail ? PREVIEW_SIZE : BG_WIDTH,
                               request->thumbnail ? PREVIEW_SIZE : BG_HEIGHT, &error);
  (void)source; (void)cancel;
  if (image)
    g_task_return_pointer (task, image, (GDestroyNotify)image_free);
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
  if (image)
    {
      if (request_matches (picture, request))
        {
          GdkTexture *texture = gdk_memory_texture_new (image->width, image->height, WALL_RGBA8,
                                                        image->pixels, image->width * 4);
          gtk_picture_set_paintable ((GtkPicture *)picture, (GdkPaintable *)texture);
          if (!request->thumbnail)
            cache_texture (request->path, texture);
          g_object_unref (texture);
        }
      image_free (image);
    }
  else if (request_matches (picture, request))
    {
      gtk_widget_set_tooltip_text ((GtkWidget *)picture, error->message);
      g_warning ("Ptyxis wallpaper: %s", error->message);
    }
  decoding = FALSE;
  decode_next ();
}

static void
decode_next (void)
{
  ImageRequest *request;
  if (decoding)
    return;
  while ((request = g_queue_pop_head (&pending)))
    {
      g_autoptr(GObject) picture = g_weak_ref_get (&request->picture);
      if (request_matches (picture, request))
        {
          GdkTexture *texture = request->thumbnail ? NULL : cached_texture (request->path);
          if (texture)
            gtk_picture_set_paintable ((GtkPicture *)picture, (GdkPaintable *)texture);
          else
            {
              g_autoptr(GTask) task = g_task_new (NULL, NULL, decode_done, NULL);
              decoding = TRUE;
              g_task_set_task_data (task, request, (GDestroyNotify)request_free);
              g_task_run_in_thread (task, decode_worker);
              return;
            }
        }
      request_free (request);
    }
}

static void
set_picture (GtkPicture *picture, const char *path, gboolean thumbnail)
{
  GdkTexture *texture = path && !thumbnail ? cached_texture (path) : NULL;
  guint ticket = ++revision;
  g_object_set_data (G_OBJECT (picture), "ptyxis-wallpaper-ticket", GUINT_TO_POINTER (ticket));
  gtk_picture_set_paintable (picture, (GdkPaintable *)texture);
  if (path && !texture)
    {
      ImageRequest *request = g_new0 (ImageRequest, 1);
      request->path = g_strdup (path);
      request->ticket = ticket;
      request->thumbnail = thumbnail;
      g_weak_ref_init (&request->picture, G_OBJECT (picture));
      if (thumbnail)
        g_queue_push_tail (&pending, request);
      else
        g_queue_push_head (&pending, request);
      decode_next ();
    }
}

static void
shell_free (Shell *shell)
{
  shells = g_slist_remove (shells, shell);
  g_free (shell->path);
  g_free (shell);
}

static void
shell_set_path (Shell *shell, char *path)
{
  g_free (shell->path);
  shell->path = path;
  if (shell->mapped && shell->picture)
    set_picture (shell->picture, path, FALSE);
}

static void
shell_random_from (Shell *shell, GPtrArray *catalog)
{
  char *path = wallpaper_pick (catalog, shell->path ? shell->path : previous_random);
  g_free (previous_random);
  previous_random = g_strdup (path);
  shell_set_path (shell, path);
}

static void
shell_random (Shell *shell)
{
  g_autoptr(GPtrArray) catalog = wallpaper_catalog ();
  shell_random_from (shell, catalog);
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
  g_autoptr(GPtrArray) catalog = NULL;
  if (!shell)
    return NULL;

  catalog = wallpaper_catalog ();
  if (*name == '\0' && catalog->len > 0)
    {
      shell_random_from (shell, catalog);
      return g_filename_display_basename (shell->path);
    }
  for (guint i = 0; i < catalog->len; i++)
    {
      const char *path = g_ptr_array_index (catalog, i);
      g_autofree char *base = g_path_get_basename (path);
      if (!g_str_equal (name, base))
        continue;
      if (!wallpaper_can_select (i, tab_count (G_OBJECT (shell->widget))))
        {
          g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_NO_SPACE,
                               "当前窗口至少要有六个标签，才能选用额外壁纸。");
          return NULL;
        }
      shell_set_path (shell, g_strdup (path));
      return g_filename_display_basename (path);
    }
  g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND,
                       "没有匹配的壁纸。请用 pwall list 查看目录。");
  return NULL;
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
  g_autoptr(GPtrArray) catalog = wallpaper_catalog ();
  const char *path = g_object_get_data (G_OBJECT (button), "wallpaper-path");
  if (!widget)
    return;
  if (path)
    {
      guint index;
      if (!g_ptr_array_find_with_equal_func (catalog, path, g_str_equal, &index))
        {
          gallery_refresh (gallery);
          set_status (gallery, "这张图片已不在 ~/壁纸 中。");
          return;
        }
      if (!wallpaper_can_select (index, tab_count (widget)))
        {
          gallery_refresh (gallery);
          set_status (gallery, "当前窗口超过五个标签页时，才能选用额外壁纸。");
          return;
        }
      shell_set_path (g_object_get_data (widget, "ptyxis-wallpaper-shell"), g_strdup (path));
    }
  else
    shell_random (g_object_get_data (widget, "ptyxis-wallpaper-shell"));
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
    ? decode_image (import->source, PREVIEW_SIZE, PREVIEW_SIZE, &error) : NULL;
  if (validation)
    {
      image_free (validation);
      path = wallpaper_move (import->source, import->tabs, &error);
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
    shell_set_path (g_object_get_data (widget, "ptyxis-wallpaper-shell"), g_strdup (path));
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
  import->source = g_strdup (path);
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
      g_autofree char *title = g_strdup_printf ("%s%s%s", selected ? "✓ " : "", name,
                                                i >= WALLPAPER_LIMIT ? "  ·  额外壁纸" : "");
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
      gtk_widget_set_sensitive (button, widget && !importing && wallpaper_can_select (i, tabs));
      g_object_set_data_full (G_OBJECT (button), "wallpaper-path", g_strdup (path), g_free);
      g_signal_connect (button, "clicked", G_CALLBACK (choose_wallpaper), gallery);
      gtk_box_append (gallery->rows, button);
      set_picture ((GtkPicture *)picture, path, TRUE);
    }
  gtk_widget_set_sensitive (gallery->add, widget && !importing && wallpaper_can_import (catalog->len, tabs));
  gtk_widget_set_sensitive (gallery->random, widget && !importing && catalog->len > 0);
  gtk_widget_set_sensitive (gallery->back, gallery->page > 0);
  gtk_widget_set_sensitive (gallery->next, gallery->page + 1 < pages);
  message = g_strdup_printf ("~/壁纸：%u 张 · 第 %u/%u 页%s", catalog->len, gallery->page + 1, pages,
                             catalog->len >= WALLPAPER_LIMIT && tabs <= WALLPAPER_LIMIT
                             ? "\n已达五张上限；当前窗口开到六个标签后可选用额外壁纸。" : "");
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
  pwall_start_control (switch_from_command, add_from_command);
  shell->mapped = TRUE;
  visible_shells++;
  if (shell->picture)
    set_picture (shell->picture, shell->path, FALSE);
}

static void
shell_unmap (GtkWidget *widget, Shell *shell)
{
  (void)widget;
  shell->mapped = FALSE;
  if (shell->picture)
    set_picture (shell->picture, NULL, FALSE);
  if (--visible_shells == 0)
    g_idle_add (clear_idle_cache, NULL);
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
  shell_random (shell);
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
