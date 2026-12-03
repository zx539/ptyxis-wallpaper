#include "catalog.h"
#include "control.h"
#include <errno.h>
#include <gio/gunixfdlist.h>
#include <stdio.h>
#include <unistd.h>

static void
usage (FILE *out)
{
  fprintf (out, "用法：pwall <list | switch | add | join> [参数]\n"
                "  pwall list                   罗列 ~/壁纸 中的图片（也可用 ls）\n"
                "  pwall switch                 随机切换当前标签的壁纸\n"
                "  pwall switch 2               选用列表里的第 2 张\n"
                "  pwall switch '席拉.png'       按文件名切换\n"
                "  pwall add 图片路径           移入 ~/壁纸 并应用（也可用 join）\n");
}

static char *
display_name (const char *path)
{
  g_autofree char *name = g_filename_display_basename (path);
  GString *safe = g_string_new (NULL);
  for (const char *p = name; *p; p = g_utf8_next_char (p))
    {
      gunichar c = g_utf8_get_char (p);
      g_string_append_unichar (safe, g_unichar_iscntrl (c) ? 0xfffd : c);
    }
  return g_string_free (safe, FALSE);
}

static gboolean
send_command (gboolean adding, const char *filename, GError **error)
{
  g_autoptr(GDBusConnection) bus = NULL;
  g_autoptr(GUnixFDList) fds = NULL;
  g_autoptr(GVariant) names = NULL;
  g_autoptr(GVariantIter) iter = NULL;
  const char *name;
  int tty = -1;
  for (int fd = STDOUT_FILENO; fd <= STDERR_FILENO; fd++)
    if (isatty (fd))
      {
        tty = fd;
        break;
      }
  if (tty < 0 && isatty (STDIN_FILENO))
    tty = STDIN_FILENO;
  if (tty < 0)
    {
      g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_FAILED, "请在要换壁纸的 Ptyxis 标签中运行此命令。");
      return FALSE;
    }

  bus = g_bus_get_sync (G_BUS_TYPE_SESSION, NULL, error);
  if (!bus)
    return FALSE;
  names = g_dbus_connection_call_sync (bus, "org.freedesktop.DBus", "/org/freedesktop/DBus",
                                       "org.freedesktop.DBus", "ListNames", NULL, G_VARIANT_TYPE ("(as)"),
                                       G_DBUS_CALL_FLAGS_NO_AUTO_START, 1500, NULL, error);
  if (!names)
    return FALSE;
  fds = g_unix_fd_list_new ();
  if (g_unix_fd_list_append (fds, tty, error) < 0)
    return FALSE;
  g_variant_get (names, "(as)", &iter);
  while (g_variant_iter_next (iter, "&s", &name))
    if (g_str_has_prefix (name, PWALL_BUS_PREFIX))
      {
        g_autoptr(GError) reply_error = NULL;
        g_autoptr(GVariant) reply = g_dbus_connection_call_with_unix_fd_list_sync (
          bus, name, PWALL_OBJECT, PWALL_INTERFACE, adding ? "Add" : "Switch",
          g_variant_new ("(h^ay)", 0, filename), G_VARIANT_TYPE ("(s)"),
          G_DBUS_CALL_FLAGS_NO_AUTO_START, adding ? 120000 : 1500, fds, NULL, NULL, &reply_error);
        if (reply)
          {
            const char *selected;
            g_autofree char *safe = NULL;
            g_variant_get (reply, "(&s)", &selected);
            safe = display_name (selected);
            g_print (adding ? "壁纸已在 ~/壁纸：%s\n" : "已切换当前标签的壁纸：%s\n", safe);
            return TRUE;
          }
        if (reply_error)
          {
            g_autofree char *remote = g_dbus_error_get_remote_error (reply_error);
            if (g_strcmp0 (remote, PWALL_REJECTED) == 0 ||
                (adding && g_error_matches (reply_error, G_IO_ERROR, G_IO_ERROR_TIMED_OUT)))
              {
                g_dbus_error_strip_remote_error (reply_error);
                g_propagate_error (error, g_steal_pointer (&reply_error));
                return FALSE;
              }
          }
      }
  g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND,
                       "没有找到对应的 Ptyxis 标签。请关闭所有 Ptyxis 窗口，重新打开后直接在该标签的本地 Shell 中运行。");
  return FALSE;
}

static void
list_wallpapers (void)
{
  g_autoptr(GPtrArray) catalog = wallpaper_catalog ();
  if (catalog->len == 0)
    g_print ("~/壁纸 中没有可用的图片。\n");
  for (guint i = 0; i < catalog->len; i++)
    {
      g_autofree char *name = display_name (g_ptr_array_index (catalog, i));
      g_print ("%u\t%s%s\n", i + 1, name, i >= WALLPAPER_LIMIT ? "  [额外壁纸，需至少 6 个标签]" : "");
    }
}

static char *
resolve_switch (const char *arg, gboolean by_name, GError **error)
{
  g_autoptr(GPtrArray) catalog = wallpaper_catalog ();
  if (catalog->len == 0)
    {
      g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND, "~/壁纸 中没有可用的图片。");
      return NULL;
    }
  if (!arg || (!by_name && g_str_equal (arg, "random")))
    return g_strdup ("");
  if (!by_name && g_ascii_isdigit (*arg))
    {
      char *tail;
      guint64 number;
      errno = 0;
      number = g_ascii_strtoull (arg, &tail, 10);
      if (!*tail)
        {
          if (errno == 0 && number > 0 && number <= catalog->len)
            return g_path_get_basename (g_ptr_array_index (catalog, number - 1));
          goto not_found;
        }
    }
  for (guint i = 0; i < catalog->len; i++)
    {
      g_autofree char *base = g_path_get_basename (g_ptr_array_index (catalog, i));
      if (g_str_equal (base, arg))
        return g_steal_pointer (&base);
    }
not_found:
  g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND,
                       "没有匹配的壁纸。请用 pwall list 查看编号或文件名。");
  return NULL;
}

int
main (int argc, char **argv)
{
  const char *command = argc > 1 ? argv[1] : NULL;
  const char *arg = argc > 2 ? argv[2] : NULL;
  gboolean literal = argc == 4 && g_strcmp0 (arg, "--") == 0;
  gboolean adding;
  g_autoptr(GError) error = NULL;
  g_autofree char *filename = NULL;
  if (!command || (argc == 2 && (g_str_equal (command, "-h") || g_str_equal (command, "--help"))))
    {
      usage (stdout);
      return 0;
    }
  if (argc == 2 && (g_str_equal (command, "list") || g_str_equal (command, "ls")))
    {
      list_wallpapers ();
      return 0;
    }

  adding = g_str_equal (command, "add") || g_str_equal (command, "join");
  if ((!adding && !g_str_equal (command, "switch")) || (argc > 3 && !literal) ||
      (argc == 3 && g_str_equal (arg, "--")) || (adding && !arg))
    {
      usage (stderr);
      return 2;
    }
  if (literal)
    arg = argv[3];
  if (adding)
    {
      filename = g_canonicalize_filename (arg, NULL);
      if (!wallpaper_validate_source (filename, &error))
        goto failed;
    }
  else
    filename = resolve_switch (arg, literal, &error);
  if (filename && send_command (adding, filename, &error))
    return 0;
failed:
  g_printerr ("pwall: %s\n", error->message);
  return 1;
}
