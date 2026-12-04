#include "catalog.h"
#include "control.h"
#include <errno.h>
#include <gio/gunixfdlist.h>
#include <stdio.h>
#include <unistd.h>

static gboolean
is_help (const char *arg)
{
  return g_str_equal (arg, "help") || g_str_equal (arg, "-h") || g_str_equal (arg, "--help");
}

static void
pool_usage (FILE *out)
{
  fprintf (out, "  pwall pool help                  显示随机池帮助（也可用 -h、--help）\n"
                "  pwall pool list                  查看本次会话的随机池\n"
                "  pwall pool add <图片>            把图库中的图片挪入随机池，不移动文件\n"
                "  pwall pool remove <图片>         把图片挪出随机池，不删除文件\n"
                "  pwall pool replace <旧图> <新图> 用池外图片替换池内图片\n"
                "\n"
                "图片可用 pwall list 的图库编号或文件名指定。随机池最多五张；池满请用 replace。\n"
                "池只在本次 Ptyxis 会话有效，关闭最后一个终端窗口后清空；改池不会主动换掉旧标签的壁纸。\n"
                "除帮助外，请在目标 Ptyxis 标签的本地 Shell 中运行随机池命令。\n");
}

static void
usage (FILE *out)
{
  fprintf (out, "用法：pwall <help | list | switch | add | join | pool> [参数]\n"
                "  pwall help                       显示此帮助（也可用 -h、--help）\n"
                "  pwall list                       列出 ~/壁纸 中的图片和编号（也可用 ls）\n"
                "  pwall switch [编号或文件名]      为当前标签换图；不指定图片时随机换一张\n"
                "  pwall add <图片路径>             移动图片到 ~/壁纸 并应用（也可用 join）\n"
                "\n"
                "switch 和 add 请在目标 Ptyxis 标签的本地 Shell 中运行。\n"
                "\n"
                "随机池：\n");
  pool_usage (out);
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

static GVariant *
send_command (const char *method, GVariant *arguments, const GVariantType *type,
              int timeout, gboolean stop_on_timeout, GError **error)
{
  g_autoptr(GVariant) parameters = g_variant_ref_sink (arguments);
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
      g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_FAILED, "请在要操作的 Ptyxis 标签的本地 Shell 中运行此命令。");
      return NULL;
    }

  bus = g_bus_get_sync (G_BUS_TYPE_SESSION, NULL, error);
  if (!bus)
    return NULL;
  names = g_dbus_connection_call_sync (bus, "org.freedesktop.DBus", "/org/freedesktop/DBus",
                                       "org.freedesktop.DBus", "ListNames", NULL, G_VARIANT_TYPE ("(as)"),
                                       G_DBUS_CALL_FLAGS_NO_AUTO_START, 1500, NULL, error);
  if (!names)
    return NULL;
  fds = g_unix_fd_list_new ();
  if (g_unix_fd_list_append (fds, tty, error) < 0)
    return NULL;
  g_variant_get (names, "(as)", &iter);
  while (g_variant_iter_next (iter, "&s", &name))
    if (g_str_has_prefix (name, PWALL_BUS_PREFIX))
      {
        g_autoptr(GError) reply_error = NULL;
        g_autoptr(GVariant) reply = g_dbus_connection_call_with_unix_fd_list_sync (
          bus, name, PWALL_OBJECT, PWALL_INTERFACE, method, parameters, type,
          G_DBUS_CALL_FLAGS_NO_AUTO_START, timeout, fds, NULL, NULL, &reply_error);
        if (reply)
          return g_steal_pointer (&reply);
        if (reply_error)
          {
            g_autofree char *remote = g_dbus_error_get_remote_error (reply_error);
            if (g_strcmp0 (remote, PWALL_REJECTED) == 0 ||
                (stop_on_timeout && g_error_matches (reply_error, G_IO_ERROR, G_IO_ERROR_TIMED_OUT)))
              {
                g_dbus_error_strip_remote_error (reply_error);
                g_propagate_error (error, g_steal_pointer (&reply_error));
                return NULL;
              }
          }
      }
  g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND,
                       "没有找到对应的 Ptyxis 标签。请关闭所有 Ptyxis 窗口，重新打开后直接在该标签的本地 Shell 中运行。");
  return NULL;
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
      g_print ("%u\t%s\n", i + 1, name);
    }
}

static char *
resolve_name (GPtrArray *catalog, const char *arg, gboolean literal,
              gboolean allow_absent, GError **error)
{
  if (!literal && g_ascii_isdigit (*arg))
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
  if (allow_absent && *arg && !strchr (arg, '/'))
    return g_strdup (arg); /* A deleted file can still be removed by its pool name. */
  for (guint i = 0; i < catalog->len; i++)
    {
      g_autofree char *base = g_path_get_basename (g_ptr_array_index (catalog, i));
      if (g_str_equal (base, arg))
        return g_steal_pointer (&base);
    }
not_found:
  g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND,
                       "没有匹配的壁纸。请用 pwall list 查看图库编号或文件名。");
  return NULL;
}

static void
print_pool (GVariant *reply, GPtrArray *catalog)
{
  g_autoptr(GVariantIter) entries = NULL;
  const char *name;
  g_variant_get (reply, "(aay)", &entries);
  if (g_variant_iter_n_children (entries) == 0)
    g_print ("当前随机池为空。\n");
  while (g_variant_iter_next (entries, "^&ay", &name))
    {
      g_autofree char *path = g_build_filename (wallpaper_dir (), name, NULL);
      g_autofree char *safe = display_name (name);
      guint index;
      if (g_ptr_array_find_with_equal_func (catalog, path, g_str_equal, &index))
        g_print ("%u\t%s\n", index + 1, safe);
      else
        g_print ("-\t%s  [不在图库，可按文件名挪出]\n", safe);
    }
}

static int
pool_command (int argc, char **argv)
{
  const char *const actions[] = {"list", "add", "remove", "replace"};
  g_autoptr(GError) error = NULL;
  g_autoptr(GPtrArray) catalog = NULL;
  g_autoptr(GVariant) reply = NULL;
  g_autofree char *first = NULL, *second = NULL;
  guint action = 0;
  gboolean literal = argc > 3 && g_str_equal (argv[3], "--");
  int offset = literal ? 4 : 3;
  if (argc == 3 && is_help (argv[2]))
    {
      pool_usage (stdout);
      return 0;
    }
  while (argc >= 3 && action < G_N_ELEMENTS (actions) && !g_str_equal (argv[2], actions[action]))
    action++;
  if (argc < 3 || action >= G_N_ELEMENTS (actions) || (literal && action == PWALL_POOL_LIST) ||
      argc - offset != (action == PWALL_POOL_LIST ? 0 : action == PWALL_POOL_REPLACE ? 2 : 1))
    {
      pool_usage (stderr);
      return 2;
    }
  catalog = wallpaper_catalog ();
  if (action != PWALL_POOL_LIST)
    {
      first = resolve_name (catalog, argv[offset], literal, action != PWALL_POOL_ADD, &error);
      if (!first)
        goto failed;
    }
  if (action == PWALL_POOL_REPLACE)
    {
      second = resolve_name (catalog, argv[offset + 1], literal, FALSE, &error);
      if (!second)
        goto failed;
    }
  reply = send_command ("Pool", g_variant_new ("(hu^ay^ay)", 0, action, first ? first : "", second ? second : ""),
                        G_VARIANT_TYPE ("(aay)"), 1500, action != PWALL_POOL_LIST, &error);
  if (!reply)
    goto failed;
  if (action == PWALL_POOL_LIST)
    print_pool (reply, catalog);
  else
    {
      g_autofree char *safe = display_name (first);
      if (action == PWALL_POOL_REPLACE)
        {
          g_autofree char *replacement = display_name (second);
          g_print ("已替换随机池壁纸：%s → %s\n", safe, replacement);
        }
      else
        g_print (action == PWALL_POOL_ADD ? "已挪入随机池：%s\n" : "已挪出随机池：%s\n", safe);
    }
  return 0;
failed:
  g_printerr ("pwall: %s\n", error->message);
  return 1;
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
  g_autoptr(GVariant) reply = NULL;
  if (!command || (argc == 2 && is_help (command)))
    {
      usage (stdout);
      return 0;
    }
  if (argc == 2 && (g_str_equal (command, "list") || g_str_equal (command, "ls")))
    {
      list_wallpapers ();
      return 0;
    }

  if (g_str_equal (command, "pool"))
    return pool_command (argc, argv);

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
  else if (!arg || (!literal && g_str_equal (arg, "random")))
    filename = g_strdup ("");
  else
    {
      g_autoptr(GPtrArray) catalog = wallpaper_catalog ();
      filename = resolve_name (catalog, arg, literal, FALSE, &error);
    }
  if (filename)
    reply = send_command (adding ? "Add" : "Switch", g_variant_new ("(h^ay)", 0, filename),
                          G_VARIANT_TYPE ("(s)"), adding ? 120000 : 1500, adding, &error);
  if (reply)
    {
      const char *selected;
      g_variant_get (reply, "(&s)", &selected);
      g_autofree char *safe = display_name (selected);
      if (adding)
        g_print ("壁纸已在 ~/壁纸：%s\n", safe);
      else if (*filename)
        g_print ("已切换当前标签的壁纸：%s\n", safe);
      else
        g_print ("已请求随机切换当前标签的壁纸（首选：%s）。\n", safe);
      return 0;
    }
failed:
  g_printerr ("pwall: %s\n", error->message);
  return 1;
}
