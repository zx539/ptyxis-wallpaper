#define _GNU_SOURCE
#include "control.h"
#include <fcntl.h>
#include <gio/gunixfdlist.h>
#include <sys/ioctl.h>
#include <unistd.h>

static PwallSwitch apply_wallpaper;
static PwallAdd import_wallpaper;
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

static void
method_call (GDBusConnection *connection, const char *sender, const char *object_path,
             const char *interface, const char *method, GVariant *parameters,
             GDBusMethodInvocation *invocation, gpointer unused)
{
  GUnixFDList *fds = g_dbus_message_get_unix_fd_list (g_dbus_method_invocation_get_message (invocation));
  g_autoptr(GVariant) filename = NULL;
  g_autoptr(GError) error = NULL;
  g_autofree char *applied = NULL;
  const char *bytes;
  gsize size;
  gint32 handle;
  int fd;
  gboolean add = g_str_equal (method, "Add");
  (void)connection; (void)sender; (void)object_path; (void)interface; (void)unused;

  g_variant_get (parameters, "(h@ay)", &handle, &filename);
  bytes = g_variant_get_fixed_array (filename, &size, 1);
  if (size > (add ? 4096u : 256u) ||
      (size && (bytes[size - 1] != '\0' || memchr (bytes, '\0', size - 1))) ||
      (add && (size <= 1 || !g_path_is_absolute (bytes))))
    {
      g_dbus_method_invocation_return_dbus_error (invocation, PWALL_REJECTED,
                                                  add ? "壁纸路径无效。" : "壁纸名称无效。");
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
      import_wallpaper (fd, bytes, invocation);
      close (fd);
      return;
    }
  applied = apply_wallpaper (fd, size ? bytes : "", &error);
  close (fd);
  if (applied)
    g_dbus_method_invocation_return_value (invocation, g_variant_new ("(s)", applied));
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
pwall_start_control (PwallSwitch switch_tab, PwallAdd add_tab)
{
  if (!apply_wallpaper)
    {
      apply_wallpaper = switch_tab;
      import_wallpaper = add_tab;
      g_bus_get (G_BUS_TYPE_SESSION, NULL, bus_ready, NULL);
    }
}
