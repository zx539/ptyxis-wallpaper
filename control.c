#define _GNU_SOURCE
#include "control.h"
#include <fcntl.h>
#include <gio/gunixfdlist.h>
#include <sys/ioctl.h>
#include <unistd.h>

static PwallSwitch apply_wallpaper;
static PwallAdd import_wallpaper;
static PwallPool manage_pool;
static const char control_xml[] =
  "<node><interface name='" PWALL_INTERFACE "'>"
  "<method name='Switch'>"
  "<arg name='terminal' type='h' direction='in'/>"
  "<arg name='filename' type='ay' direction='in'/>"
  "<arg name='applied' type='s' direction='out'/>"
  "</method>"
  "<method name='Add'>"
  "<arg name='terminal' type='h' direction='in'/>"
  "<arg name='path' type='ay' direction='in'/>"
  "<arg name='applied' type='s' direction='out'/>"
  "</method>"
  "<method name='Pool'>"
  "<arg name='terminal' type='h' direction='in'/>"
  "<arg name='action' type='u' direction='in'/>"
  "<arg name='first' type='ay' direction='in'/>"
  "<arg name='second' type='ay' direction='in'/>"
  "<arg name='entries' type='aay' direction='out'/>"
  "</method></interface></node>";

gboolean
pwall_pty_matches (int master_fd, const struct stat *tty)
{
  struct stat peer;
  gboolean matches = FALSE;
  int fd = ioctl (master_fd, TIOCGPTPEER, O_RDONLY | O_NOCTTY | O_CLOEXEC);
  if (fd >= 0)
    {
      matches = fstat (fd, &peer) == 0 && peer.st_dev == tty->st_dev &&
                peer.st_ino == tty->st_ino && peer.st_rdev == tty->st_rdev;
      close (fd);
    }
  return matches;
}

static const char *
checked_bytestring (GVariant *value, gsize limit)
{
  gsize size;
  const char *bytes = g_variant_get_fixed_array (value, &size, 1);
  return size && size <= limit && bytes[size - 1] == '\0' &&
         !memchr (bytes, '\0', size - 1) ? bytes : NULL;
}

static void
method_call (GDBusConnection *connection, const char *sender, const char *object_path,
             const char *interface, const char *method, GVariant *parameters,
             GDBusMethodInvocation *invocation, gpointer unused)
{
  GUnixFDList *fds = g_dbus_message_get_unix_fd_list (g_dbus_method_invocation_get_message (invocation));
  g_autoptr(GVariant) first_arg = NULL, second_arg = NULL;
  g_autoptr(GError) error = NULL;
  g_autofree char *applied = NULL;
  GVariant *reply = NULL;
  const char *first, *second = NULL;
  guint32 action = 0;
  gint32 handle;
  int fd;
  gboolean add = g_str_equal (method, "Add");
  gboolean pool = g_str_equal (method, "Pool");
  (void)connection; (void)sender; (void)object_path; (void)interface; (void)unused;

  if (pool)
    g_variant_get (parameters, "(hu@ay@ay)", &handle, &action, &first_arg, &second_arg);
  else
    g_variant_get (parameters, "(h@ay)", &handle, &first_arg);
  first = checked_bytestring (first_arg, add ? 4096 : 256);
  if (pool)
    second = checked_bytestring (second_arg, 256);
  if (!first || (add && !g_path_is_absolute (first)) ||
      (pool && (!second || action > PWALL_POOL_REPLACE ||
                (*first != '\0') != (action != PWALL_POOL_LIST) ||
                (*second != '\0') != (action == PWALL_POOL_REPLACE) ||
                strchr (first, '/') || strchr (second, '/'))))
    {
      g_dbus_method_invocation_return_dbus_error (invocation, PWALL_REJECTED,
                                                  add ? "壁纸路径无效。" : "壁纸名称或命令参数无效。");
      return;
    }
  fd = fds && handle >= 0 && handle < g_unix_fd_list_get_length (fds) ? g_unix_fd_list_get (fds, handle, NULL) : -1;
  if (fd < 0)
    {
      g_dbus_method_invocation_return_dbus_error (invocation, PWALL_NO_TAB, "没有可识别的终端设备。");
      return;
    }
  if (add)
    {
      import_wallpaper (fd, first, invocation);
      close (fd);
      return;
    }
  if (pool)
    reply = manage_pool (fd, action, first, second, &error);
  else if ((applied = apply_wallpaper (fd, first, &error)))
    reply = g_variant_new ("(s)", applied);
  close (fd);
  if (reply)
    g_dbus_method_invocation_return_value (invocation, reply);
  else
    g_dbus_method_invocation_return_dbus_error (invocation,
                                               error ? PWALL_REJECTED : PWALL_NO_TAB,
                                               error ? error->message : "此进程没有对应的标签页。");
}

static void
bus_ready (GObject *source, GAsyncResult *result, gpointer unused)
{
  static const GDBusInterfaceVTable vtable = { .method_call = method_call };
  g_autoptr(GError) error = NULL;
  g_autoptr(GDBusConnection) bus = g_bus_get_finish (result, &error);
  g_autoptr(GDBusNodeInfo) info = g_dbus_node_info_new_for_xml (control_xml, NULL);
  g_autofree char *name = g_strdup_printf (PWALL_BUS_PREFIX "p%ld", (long)getpid ());
  (void)source; (void)unused;
  if (!bus || !g_dbus_connection_register_object (bus, PWALL_OBJECT, info->interfaces[0], &vtable, NULL, NULL, &error))
    {
      g_warning ("Ptyxis wallpaper command: %s", error->message);
      apply_wallpaper = NULL;
      return;
    }
  g_bus_own_name_on_connection (bus, name, G_BUS_NAME_OWNER_FLAGS_NONE, NULL, NULL, NULL, NULL);
}

void
pwall_start_control (PwallSwitch switch_tab, PwallAdd add_tab, PwallPool pool_tab)
{
  if (!apply_wallpaper)
    {
      apply_wallpaper = switch_tab;
      import_wallpaper = add_tab;
      manage_pool = pool_tab;
      g_bus_get (G_BUS_TYPE_SESSION, NULL, bus_ready, NULL);
    }
}
